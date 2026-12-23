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

// 通过系统 shell 执行命令并收集 stdout；返回命令是否以 0 退出。
bool runShellCommand(const std::string& command, std::string& output) {
#ifdef _WIN32
  FILE* pipe = _popen(command.c_str(), "rb");
#else
  FILE* pipe = popen(command.c_str(), "r");
#endif
  if (pipe == nullptr) return false;
  char buffer[4096];
  while (const size_t n = std::fread(buffer, 1, sizeof(buffer), pipe)) output.append(buffer, n);
#ifdef _WIN32
  const int status = _pclose(pipe);
#else
  const int status = pclose(pipe);
#endif
  if (status != 0) return false;
  return true;
}

#ifdef _WIN32
// 在父进程环境基础上覆盖给定变量，返回 CreateProcessW 需要的双 NUL 结尾环境块（不改进程全局环境）。
std::vector<wchar_t> buildChildEnvBlock(const std::vector<std::pair<std::string, std::string>>& env) {
  auto ieq = [](std::wstring_view a, std::wstring_view b) {
    return a.size() == b.size() && _wcsnicmp(a.data(), b.data(), a.size()) == 0;
  };
  std::vector<std::wstring> entries;
  std::vector<bool> overridden(env.size(), false);
  if (LPWCH block = GetEnvironmentStringsW()) {
    for (const wchar_t* p = block; *p != L'\0'; p += wcslen(p) + 1) {
      std::wstring entry(p);
      const size_t eq = entry.find(L'=');
      const std::wstring name = eq == std::wstring::npos ? entry : entry.substr(0, eq);
      bool replaced = false;
      for (size_t i = 0; i < env.size(); ++i) {
        if (!ieq(name, utf::utf8ToWide(env[i].first))) continue;
        entries.push_back(utf::utf8ToWide(env[i].first) + L"=" + utf::utf8ToWide(env[i].second));
        overridden[i] = true;
        replaced = true;
        break;
      }
      if (!replaced) entries.push_back(std::move(entry));
    }
    FreeEnvironmentStringsW(block);
  }
  for (size_t i = 0; i < env.size(); ++i) {
    if (!overridden[i]) entries.push_back(utf::utf8ToWide(env[i].first) + L"=" + utf::utf8ToWide(env[i].second));
  }
  // CreateProcessW 要求环境块按名称（不区分大小写）排序
  std::sort(entries.begin(), entries.end(), [](const std::wstring& a, const std::wstring& b) {
    return _wcsicmp(a.c_str(), b.c_str()) < 0;
  });
  std::vector<wchar_t> out;
  for (const auto& e : entries) {
    out.insert(out.end(), e.begin(), e.end());
    out.push_back(L'\0');
  }
  out.push_back(L'\0');
  return out;
}
#endif

}  // namespace

// 带超时的命令执行（Windows：CreateProcessW + 匿名管道读 stdout，超时 TerminateProcess）。
// env 非空时只为该子进程构造环境块（不改进程全局环境）。
bool runShellCommandWithTimeout(const std::string& command, std::string& output, int64_t timeout_ms,
                                bool& timed_out,
                                const std::vector<std::pair<std::string, std::string>>& env) {
  timed_out = false;
#ifdef _WIN32
  if (timeout_ms <= 0 && env.empty()) return runShellCommand(command, output);
  SECURITY_ATTRIBUTES sa{sizeof(SECURITY_ATTRIBUTES), nullptr, TRUE};
  HANDLE read_pipe = nullptr;
  HANDLE write_pipe = nullptr;
  if (!CreatePipe(&read_pipe, &write_pipe, &sa, 0)) return false;
  SetHandleInformation(read_pipe, HANDLE_FLAG_INHERIT, 0);
  STARTUPINFOW si{};
  si.cb = sizeof(si);
  si.dwFlags = STARTF_USESTDHANDLES | STARTF_USESHOWWINDOW;
  si.wShowWindow = SW_HIDE;
  si.hStdOutput = write_pipe;
  si.hStdError = write_pipe;
  si.hStdInput = GetStdHandle(STD_INPUT_HANDLE);
  PROCESS_INFORMATION pi{};
  std::wstring cmdline = L"cmd.exe /d /s /c \"" + utf::utf8ToWide(command) + L"\"";
  // 用 Job 对象把 cmd.exe 和它派生的 helper 一起管住：只 TerminateProcess 会留下孤儿进程。
  HANDLE job = CreateJobObjectW(nullptr, nullptr);
  if (job != nullptr) {
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION limit{};
    limit.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    if (!SetInformationJobObject(job, JobObjectExtendedLimitInformation, &limit, sizeof(limit))) {
      CloseHandle(job);
      job = nullptr;
    }
  }
  std::vector<wchar_t> env_block;
  LPVOID env_ptr = nullptr;
  if (!env.empty()) {
    env_block = buildChildEnvBlock(env);
    env_ptr = env_block.data();
  }
  // 传了 UTF-16 环境块就必须带 CREATE_UNICODE_ENVIRONMENT，否则系统按 ANSI 解释
  DWORD spawn_flags = CREATE_NO_WINDOW | CREATE_SUSPENDED;
  if (env_ptr != nullptr) spawn_flags |= CREATE_UNICODE_ENVIRONMENT;
  const BOOL started = CreateProcessW(nullptr, cmdline.data(), nullptr, nullptr, TRUE, spawn_flags, env_ptr, nullptr, &si, &pi);
  CloseHandle(write_pipe);
  if (!started) {
    if (job != nullptr) CloseHandle(job);
    CloseHandle(read_pipe);
    return false;
  }
  // 入不了 Job 就放弃 Job，保证 stop_child 退回 TerminateProcess（否则 TerminateJobObject 打空）。
  if (job != nullptr && !AssignProcessToJobObject(job, pi.hProcess)) {
    CloseHandle(job);
    job = nullptr;
  }
  if (ResumeThread(pi.hThread) == static_cast<DWORD>(-1)) {
    TerminateProcess(pi.hProcess, 1);
    WaitForSingleObject(pi.hProcess, 2000);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    if (job != nullptr) CloseHandle(job);
    CloseHandle(read_pipe);
    return false;
  }
  const auto deadline = timeout_ms > 0 ? std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms)
                                        : std::chrono::steady_clock::time_point::max();
  constexpr size_t kMaxOutputBytes = 1024u * 1024u;
  bool overflow = false;
  auto stop_child = [&] {
    if (job != nullptr) TerminateJobObject(job, 1);
    else TerminateProcess(pi.hProcess, 1);
    WaitForSingleObject(pi.hProcess, 2000);
  };
  char chunk[4096];
  for (;;) {
    // 截止时间每轮先查：管道持续可读时也不能绕过超时。
    if (std::chrono::steady_clock::now() >= deadline) {
      timed_out = true;
      stop_child();
      break;
    }
    DWORD available = 0;
    if (PeekNamedPipe(read_pipe, nullptr, 0, nullptr, &available, nullptr) && available > 0) {
      DWORD read = 0;
      if (ReadFile(read_pipe, chunk, sizeof(chunk), &read, nullptr) && read > 0) {
        output.append(chunk, read);
        if (output.size() > kMaxOutputBytes) {
          overflow = true;
          stop_child();
          break;
        }
        continue;
      }
    }
    if (WaitForSingleObject(pi.hProcess, 20) == WAIT_OBJECT_0) {
      // 进程已退出：把管道里的剩余内容读空再收尾。
      while (PeekNamedPipe(read_pipe, nullptr, 0, nullptr, &available, nullptr) && available > 0) {
        DWORD read = 0;
        if (!ReadFile(read_pipe, chunk, sizeof(chunk), &read, nullptr) || read == 0) break;
        output.append(chunk, read);
      }
      break;
    }
  }
  DWORD exit_code = 1;
  GetExitCodeProcess(pi.hProcess, &exit_code);
  CloseHandle(pi.hThread);
  CloseHandle(pi.hProcess);
  if (job != nullptr) CloseHandle(job);
  CloseHandle(read_pipe);
  return !timed_out && !overflow && exit_code == 0;
#else
  // POSIX：fork + pipe 捕获 stdout/stderr，poll 轮询 deadline，超时杀进程组，输出上限 1MB。
  // env 非空时在 fork 前拼好 NAME=VALUE 列表，子进程只替换 environ 指针后 exec（不改进程全局环境）。
  int pipefd[2]{-1, -1};
  if (::pipe(pipefd) != 0) return false;
  std::vector<std::string> env_storage;
  if (!env.empty()) {
    for (char** e = environ; e != nullptr && *e != nullptr; ++e) {
      const std::string_view entry(*e);
      const size_t eq = entry.find('=');
      const std::string_view name = entry.substr(0, eq);
      bool overridden = false;
      for (const auto& [k, v] : env) {
        if (k == name) { overridden = true; break; }
      }
      if (!overridden) env_storage.emplace_back(entry);
    }
    for (const auto& [k, v] : env) env_storage.push_back(k + "=" + v);
  }
  std::vector<char*> envp;
  envp.reserve(env_storage.size() + 1);
  for (auto& e : env_storage) envp.push_back(e.data());
  envp.push_back(nullptr);
  const pid_t pid = ::fork();
  if (pid < 0) {
    ::close(pipefd[0]);
    ::close(pipefd[1]);
    return false;
  }
  if (pid == 0) {
    ::setpgid(0, 0);
    ::dup2(pipefd[1], STDOUT_FILENO);
    ::dup2(pipefd[1], STDERR_FILENO);
    ::close(pipefd[0]);
    ::close(pipefd[1]);
    if (!env.empty()) ::environ = envp.data();
    const char* argv[] = {"sh", "-c", command.c_str(), nullptr};
    ::execvp("sh", const_cast<char* const*>(argv));
    ::_exit(127);
  }
  ::close(pipefd[1]);
  const auto deadline = timeout_ms > 0 ? std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms)
                                        : std::chrono::steady_clock::time_point::max();
  constexpr size_t kMaxOutputBytes = 1024u * 1024u;
  bool overflow = false;
  bool exited = false;
  int status = 0;
  char chunk[4096];
  auto readSome = [&]() -> bool {
    const ssize_t n = ::read(pipefd[0], chunk, sizeof(chunk));
    if (n <= 0) return false;
    output.append(chunk, static_cast<size_t>(n));
    if (output.size() > kMaxOutputBytes) { overflow = true; return false; }
    return true;
  };
  bool pipe_eof = false;
  while (true) {
    // deadline 在循环顶检查：高频输出（读后 continue）也不能绕过超时
    if (std::chrono::steady_clock::now() >= deadline) { timed_out = true; break; }
    if (!pipe_eof) {
      struct pollfd pfd{pipefd[0], POLLIN, 0};
      const int pr = ::poll(&pfd, 1, 20);
      if (pr > 0 && (pfd.revents & (POLLIN | POLLHUP))) {
        if (readSome()) continue;
        if (overflow) break;
        pipe_eof = true;  // 读端 EOF：不再 poll（POLLHUP 会让 poll 立即返回导致空转），改为短暂等待子进程
      }
    } else {
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    const pid_t w = ::waitpid(pid, &status, WNOHANG);
    if (w == pid) { exited = true; break; }
  }
  // 进程退出后把管道里剩余的输出读空（退出与 waitpid 之间写入的可能还在缓冲里）
  if (exited && !overflow) {
    struct pollfd pfd{pipefd[0], POLLIN, 0};
    while (!overflow && ::poll(&pfd, 1, 0) > 0 && (pfd.revents & (POLLIN | POLLHUP))) {
      if (!readSome()) break;
    }
  }
  if (timed_out || overflow) {
    ::kill(-pid, SIGKILL);
    ::kill(pid, SIGKILL);
    while (::waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
    exited = true;
  }
  ::close(pipefd[0]);
  return exited && !timed_out && !overflow && WIFEXITED(status) && WEXITSTATUS(status) == 0;
#endif
}

// 临时注入环境变量执行命令（命令子进程继承），结束后恢复原值，避免污染其他线程的进程环境。
#ifdef _WIN32
bool runShellCommandWithEnv(const std::string& command,
                            const std::vector<std::pair<std::string, std::string>>& env,
                            std::string& output, int64_t timeout_ms, bool* timed_out) {
  bool command_timed_out = false;
  const bool ok = runShellCommandWithTimeout(command, output, timeout_ms, command_timed_out, env);
  if (timed_out != nullptr) *timed_out = command_timed_out;
  return ok;
}
#else
bool runShellCommandWithEnv(const std::string& command,
                            const std::vector<std::pair<std::string, std::string>>& env,
                            std::string& output, int64_t timeout_ms, bool* timed_out) {
  bool command_timed_out = false;
  const bool ok = runShellCommandWithTimeout(command, output, timeout_ms, command_timed_out, env);
  if (timed_out != nullptr) *timed_out = command_timed_out;
  return ok;
}
#endif

}  // namespace dsh::llm::detail
