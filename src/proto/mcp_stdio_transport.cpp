#include "proto/mcp_client.h"

#include "base/crypto.h"
#include "base/pipe_io.h"
#include "base/utf.h"
#include "base/win_args.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <mutex>
#include <thread>
#include <unordered_map>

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
#include <cstdlib>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
extern char** environ;
#endif

namespace dsh::proto {

namespace {

constexpr size_t kMaxStdioFrameBytes = 64u * 1024u * 1024u;

#ifdef _WIN32
// 创建父端异步重叠读、子端同步可继承写的 stdout 命名管道，使常驻读线程实现 0% 空闲 CPU 与即时取消
bool createWinOverlappedStdoutPipe(HANDLE* out_parent_read, HANDLE* out_child_write) {
  static std::atomic<uint64_t> seq{0};
  const std::wstring pipe_name =
      L"\\\\.\\pipe\\dsh_mcp_out_" + std::to_wstring(GetCurrentProcessId()) +
      L"_" + std::to_wstring(seq.fetch_add(1, std::memory_order_relaxed));

  HANDLE parent_r = CreateNamedPipeW(
      pipe_name.c_str(),
      PIPE_ACCESS_INBOUND | FILE_FLAG_OVERLAPPED | FILE_FLAG_FIRST_PIPE_INSTANCE,
      PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT,
      1, 65536, 65536, 0, nullptr);
  if (parent_r == INVALID_HANDLE_VALUE) return false;

  SECURITY_ATTRIBUTES sa{};
  sa.nLength = sizeof(sa);
  sa.bInheritHandle = TRUE;
  HANDLE child_w = CreateFileW(
      pipe_name.c_str(),
      GENERIC_WRITE,
      0, &sa, OPEN_EXISTING,
      FILE_ATTRIBUTE_NORMAL, nullptr);
  if (child_w == INVALID_HANDLE_VALUE) {
    CloseHandle(parent_r);
    return false;
  }
  *out_parent_read = parent_r;
  *out_child_write = child_w;
  return true;
}

std::wstring upperKeyW(std::wstring_view k) {
  std::wstring u(k);
  for (wchar_t& ch : u) {
    if (ch >= L'a' && ch <= L'z') ch = static_cast<wchar_t>(ch - L'a' + L'A');
  }
  return u;
}
#endif

}  // namespace

// Stdio 持久会话：独立后台读线程实时分发 JSON-RPC 响应、tools/list_changed 通知与断线事件
struct McpClient::StdioSession {
  struct PendingWaiter {
    bool done = false;
    bool failed = false;
    std::string error;
    nlohmann::json response;
  };

#ifdef _WIN32
  HANDLE process = nullptr;
  HANDLE job = nullptr;
  HANDLE stdin_write = nullptr;
  HANDLE stdout_read = nullptr;
  HANDLE stop_event = nullptr;
#else
  pid_t pid = -1;
  int stdin_fd = -1;
  int stdout_fd = -1;
  int wake_read_fd = -1;
  int wake_write_fd = -1;
#endif

  std::stop_source stop_src;
  std::thread reader_thread;
  std::mutex write_mu;
  std::mutex mu;
  std::condition_variable cv;
  bool closed = false;
  std::string close_error;
  std::unordered_map<int64_t, std::shared_ptr<PendingWaiter>> pending;

  void signalStop() noexcept {
    stop_src.request_stop();
#ifdef _WIN32
    if (stop_event) SetEvent(stop_event);
    if (stdout_read) CancelIoEx(stdout_read, nullptr);
#else
    if (wake_write_fd >= 0) {
      const char b = 'x';
      (void)::write(wake_write_fd, &b, 1);
    }
#endif
  }

  void closeWriteEnd() noexcept {
    std::lock_guard<std::mutex> wlk(write_mu);
#ifdef _WIN32
    if (stdin_write) {
      CancelIoEx(stdin_write, nullptr);
      CloseHandle(stdin_write);
      stdin_write = nullptr;
    }
#else
    if (stdin_fd >= 0) {
      ::close(stdin_fd);
      stdin_fd = -1;
    }
#endif
  }

  void terminateProcess() noexcept {
#ifdef _WIN32
    if (process) {
      if (WaitForSingleObject(process, 250) == WAIT_TIMEOUT) {
        if (job) TerminateJobObject(job, 1);
        TerminateProcess(process, 1);
        WaitForSingleObject(process, 250);
      }
    }
    if (job) {
      CloseHandle(job);
      job = nullptr;
    }
#else
    if (pid > 0) {
      int status = 0;
      bool exited = false;
      for (int i = 0; i < 10; ++i) {
        if (::waitpid(pid, &status, WNOHANG) > 0) {
          exited = true;
          break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
      }
      if (!exited) {
        ::kill(-pid, SIGTERM);
        for (int i = 0; i < 50; ++i) {
          if (::waitpid(pid, &status, WNOHANG) > 0) {
            exited = true;
            break;
          }
          std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
      }
      if (!exited) {
        ::kill(-pid, SIGKILL);
        ::waitpid(pid, &status, 0);
      }
      pid = -1;
    }
#endif
  }

  void releaseReadHandles() noexcept {
#ifdef _WIN32
    if (stdout_read) {
      CloseHandle(stdout_read);
      stdout_read = nullptr;
    }
    if (process) {
      CloseHandle(process);
      process = nullptr;
    }
    if (stop_event) {
      CloseHandle(stop_event);
      stop_event = nullptr;
    }
#else
    if (stdout_fd >= 0) {
      ::close(stdout_fd);
      stdout_fd = -1;
    }
    if (wake_read_fd >= 0) {
      ::close(wake_read_fd);
      wake_read_fd = -1;
    }
    if (wake_write_fd >= 0) {
      ::close(wake_write_fd);
      wake_write_fd = -1;
    }
#endif
  }

  ~StdioSession() {
    signalStop();
    closeWriteEnd();
    terminateProcess();
    if (reader_thread.joinable()) {
      if (reader_thread.get_id() == std::this_thread::get_id()) reader_thread.detach();
      else reader_thread.join();
    }
    releaseReadHandles();
  }
};

void McpClient::closeStdioSession() {
  std::shared_ptr<StdioSession> sess;
  {
    std::lock_guard<std::mutex> lk(stdio_start_mu_);
    sess = std::move(stdio_);
  }
  if (!sess) return;

  sess->signalStop();
  sess->closeWriteEnd();
  {
    std::lock_guard<std::mutex> lk(sess->mu);
    sess->closed = true;
    for (auto& [_, w] : sess->pending) {
      w->done = true;
      w->failed = true;
      w->error = "MCP stdio session closed";
    }
    sess->pending.clear();
  }
  sess->cv.notify_all();
  sess->terminateProcess();
  if (sess->reader_thread.joinable()) {
    if (sess->reader_thread.get_id() == std::this_thread::get_id()) {
      sess->reader_thread.detach();
    } else {
      sess->reader_thread.join();
    }
  }
  sess->releaseReadHandles();
  initialized_.store(false, std::memory_order_release);
}

Result<void> McpClient::ensureStdioStarted() {
  std::lock_guard<std::mutex> start_lk(stdio_start_mu_);
  if (closing_.load(std::memory_order_acquire)) {
    return Error::make(ErrorDomain::Cancelled, "MCP_CLOSED", "MCP client is closing");
  }
  if (stdio_) {
    std::shared_ptr<StdioSession> stale;
    {
      std::lock_guard<std::mutex> lk(stdio_->mu);
      if (!stdio_->closed) return Result<void>::success();
      // 旧会话已意外断开，将所有权移出锁作用域后再停机、回收线程并释放句柄
      stale = std::move(stdio_);
    }
    if (stale) {
      stale->signalStop();
      stale->closeWriteEnd();
      stale->terminateProcess();
      if (stale->reader_thread.joinable()) {
        if (stale->reader_thread.get_id() == std::this_thread::get_id()) {
          stale->reader_thread.detach();
        } else {
          stale->reader_thread.join();
        }
      }
      stale->releaseReadHandles();
    }
  }

  if (cfg_.command.empty()) {
    return Error::make(ErrorDomain::Mcp, "MCP_INVALID_COMMAND",
                       "MCP stdio command is empty for server: " + cfg_.name);
  }

  // 启动子进程前先展开所有凭据模板，缺失凭据立即返回 MISSING_CREDENTIAL（绝不启动子进程）
  auto cmd_res = resolveTemplateValue(cfg_.command);
  if (!cmd_res) return cmd_res.error();
  std::vector<std::string> resolved_args;
  resolved_args.reserve(cfg_.args.size());
  for (const auto& a : cfg_.args) {
    auto ar = resolveTemplateValue(a);
    if (!ar) return ar.error();
    resolved_args.push_back(std::move(ar.value()));
  }
  auto cwd_res = resolveTemplateValue(cfg_.cwd);
  if (!cwd_res) return cwd_res.error();

  std::vector<std::pair<std::string, std::string>> resolved_env;
  resolved_env.reserve(cfg_.env.size());
  for (const auto& [k, v] : cfg_.env) {
    auto vr = resolveTemplateValue(v);
    if (!vr) {
      for (auto& [_, ev] : resolved_env) crypto::secureWipeMemory(ev.data(), ev.size());
      return vr.error();
    }
    resolved_env.emplace_back(k, std::move(vr.value()));
  }
  struct EnvWiper {
    std::vector<std::pair<std::string, std::string>>* env;
    ~EnvWiper() {
      for (auto& [_, ev] : *env) {
        if (!ev.empty()) crypto::secureWipeMemory(ev.data(), ev.size());
      }
    }
  } env_wiper{&resolved_env};

  auto sess = std::make_shared<StdioSession>();

#ifdef _WIN32
  HANDLE child_stdin_read = nullptr;
  HANDLE child_stdin_write = nullptr;
  HANDLE child_stdout_read = nullptr;
  HANDLE child_stdout_write = nullptr;

  if (!pipe_io::createWinOverlappedStdinPipe(&child_stdin_read, &child_stdin_write, "mcp_in")) {
    return Error::make(ErrorDomain::Mcp, "MCP_PIPE_ERROR", "CreateNamedPipe(stdin) failed");
  }
  if (!createWinOverlappedStdoutPipe(&child_stdout_read, &child_stdout_write)) {
    CloseHandle(child_stdin_read);
    CloseHandle(child_stdin_write);
    return Error::make(ErrorDomain::Mcp, "MCP_PIPE_ERROR", "CreateNamedPipe(stdout) failed");
  }
  HANDLE stop_ev = CreateEventW(nullptr, TRUE, FALSE, nullptr);
  if (!stop_ev) {
    CloseHandle(child_stdin_read);
    CloseHandle(child_stdin_write);
    CloseHandle(child_stdout_read);
    CloseHandle(child_stdout_write);
    return Error::make(ErrorDomain::Mcp, "MCP_EVENT_ERROR", "CreateEventW failed");
  }

  SECURITY_ATTRIBUTES nul_sa{};
  nul_sa.nLength = sizeof(nul_sa);
  nul_sa.bInheritHandle = TRUE;
  HANDLE nul_err = CreateFileW(L"NUL", GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                               &nul_sa, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);

  // 复用 base/win_args.h 构建符合 CommandLineToArgvW 规范的宽字符命令行
  const std::wstring cmdline = buildWinCommandLine(cmd_res.value(), resolved_args);

  std::wstring env_block;
  void* env_ptr = nullptr;
  // 以挂起态创建子进程，确保先完成 Job Object 绑定再恢复执行，消除孙进程逃逸窗口
  DWORD create_flags = CREATE_NO_WINDOW | CREATE_SUSPENDED;
  if (!resolved_env.empty()) {
    std::vector<std::pair<std::wstring, std::wstring>> merged_env;
    struct WideEnvWiper {
      std::vector<std::pair<std::wstring, std::wstring>>* env;
      ~WideEnvWiper() {
        for (auto& [_, ev_val] : *env) {
          if (!ev_val.empty()) {
            crypto::secureWipeMemory(ev_val.data(), ev_val.size() * sizeof(wchar_t));
          }
        }
      }
    } wide_env_wiper{&merged_env};

    if (LPWCH cur_env = GetEnvironmentStringsW(); cur_env != nullptr) {
      const wchar_t* p = cur_env;
      while (*p != L'\0') {
        std::wstring entry(p);
        p += entry.size() + 1;
        const size_t eq = entry.find(L'=', 1);
        if (eq != std::wstring::npos) {
          merged_env.emplace_back(entry.substr(0, eq), entry.substr(eq + 1));
        }
      }
      FreeEnvironmentStringsW(cur_env);
    }
    for (const auto& [k, v] : resolved_env) {
      const std::wstring wk = utf::utf8ToWide(k);
      std::wstring wv = utf::utf8ToWide(v);
      const std::wstring uk = upperKeyW(wk);
      bool replaced = false;
      for (auto& [ek, ev_val] : merged_env) {
        if (upperKeyW(ek) == uk) {
          if (!ev_val.empty()) {
            crypto::secureWipeMemory(ev_val.data(), ev_val.size() * sizeof(wchar_t));
          }
          ek = wk;
          ev_val = std::move(wv);
          replaced = true;
          break;
        }
      }
      if (!replaced) merged_env.emplace_back(wk, std::move(wv));
      if (!wv.empty()) {
        crypto::secureWipeMemory(wv.data(), wv.size() * sizeof(wchar_t));
      }
    }
    std::sort(merged_env.begin(), merged_env.end(),
              [](const auto& a, const auto& b) { return upperKeyW(a.first) < upperKeyW(b.first); });
    for (const auto& [ek, ev_val] : merged_env) {
      env_block.append(ek);
      env_block.push_back(L'=');
      env_block.append(ev_val);
      env_block.push_back(L'\0');
    }
    env_block.push_back(L'\0');
    env_ptr = env_block.data();
    create_flags |= CREATE_UNICODE_ENVIRONMENT;
  }

  STARTUPINFOEXW siex{};
  siex.StartupInfo.cb = sizeof(siex);
  siex.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
  siex.StartupInfo.hStdInput = child_stdin_read;
  siex.StartupInfo.hStdOutput = child_stdout_write;
  siex.StartupInfo.hStdError = (nul_err && nul_err != INVALID_HANDLE_VALUE) ? nul_err : child_stdout_write;

  std::vector<HANDLE> inherit_handles;
  for (HANDLE h : {siex.StartupInfo.hStdInput, siex.StartupInfo.hStdOutput, siex.StartupInfo.hStdError}) {
    if (h != nullptr && h != INVALID_HANDLE_VALUE) inherit_handles.push_back(h);
  }
  std::sort(inherit_handles.begin(), inherit_handles.end());
  inherit_handles.erase(std::unique(inherit_handles.begin(), inherit_handles.end()), inherit_handles.end());

  SIZE_T attr_list_size = 0;
  InitializeProcThreadAttributeList(nullptr, 1, 0, &attr_list_size);
  std::vector<unsigned char> attr_buf(attr_list_size);
  bool attr_initialized = false;
  if (!attr_buf.empty() && !inherit_handles.empty()) {
    siex.lpAttributeList = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(attr_buf.data());
    if (InitializeProcThreadAttributeList(siex.lpAttributeList, 1, 0, &attr_list_size)) {
      attr_initialized = true;
      if (UpdateProcThreadAttribute(siex.lpAttributeList, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST,
                                    inherit_handles.data(), inherit_handles.size() * sizeof(HANDLE),
                                    nullptr, nullptr)) {
        create_flags |= EXTENDED_STARTUPINFO_PRESENT;
      }
    }
  }
  if ((create_flags & EXTENDED_STARTUPINFO_PRESENT) == 0) {
    siex.StartupInfo.cb = sizeof(STARTUPINFOW);
  }

  PROCESS_INFORMATION pi{};
  std::vector<wchar_t> cmd_buf(cmdline.begin(), cmdline.end());
  cmd_buf.push_back(L'\0');
  const std::wstring w_cwd = cwd_res.value().empty() ? std::wstring{} : utf::utf8ToWide(cwd_res.value());

  BOOL ok = CreateProcessW(nullptr, cmd_buf.data(), nullptr, nullptr, TRUE,
                           create_flags, env_ptr,
                           w_cwd.empty() ? nullptr : w_cwd.c_str(),
                           &siex.StartupInfo, &pi);
  const DWORD spawn_err = ok ? 0 : GetLastError();
  if (!env_block.empty()) {
    crypto::secureWipeMemory(env_block.data(), env_block.size() * sizeof(wchar_t));
  }
  if (attr_initialized) DeleteProcThreadAttributeList(siex.lpAttributeList);

  CloseHandle(child_stdin_read);
  CloseHandle(child_stdout_write);
  if (nul_err && nul_err != INVALID_HANDLE_VALUE) CloseHandle(nul_err);

  if (!ok) {
    CloseHandle(child_stdin_write);
    CloseHandle(child_stdout_read);
    CloseHandle(stop_ev);
    return Error::make(ErrorDomain::Mcp, "MCP_SPAWN_FAILED",
                       "Failed to launch MCP stdio process '" + cfg_.command +
                           "' (Win32 error " + std::to_string(spawn_err) + ")");
  }

  HANDLE job = CreateJobObjectW(nullptr, nullptr);
  if (job) {
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION jeli{};
    jeli.BasicLimitInformation.LimitFlags =
        JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE | JOB_OBJECT_LIMIT_BREAKAWAY_OK;
    SetInformationJobObject(job, JobObjectExtendedLimitInformation, &jeli, sizeof(jeli));
    AssignProcessToJobObject(job, pi.hProcess);
  }
  ResumeThread(pi.hThread);
  CloseHandle(pi.hThread);

  sess->process = pi.hProcess;
  sess->job = job;
  sess->stdin_write = child_stdin_write;
  sess->stdout_read = child_stdout_read;
  sess->stop_event = stop_ev;
#else
  auto closeFd = [](int& fd) {
    if (fd >= 0) {
      ::close(fd);
      fd = -1;
    }
  };
  auto setCloExec = [](int fd) {
    if (fd >= 0) (void)::fcntl(fd, F_SETFD, FD_CLOEXEC);
  };

  int in_pipe[2]{-1, -1};
  int out_pipe[2]{-1, -1};
  int wake_pipe[2]{-1, -1};
  int exec_pipe[2]{-1, -1};
  if (::pipe(in_pipe) != 0 || ::pipe(out_pipe) != 0 || ::pipe(wake_pipe) != 0 || ::pipe(exec_pipe) != 0) {
    closeFd(in_pipe[0]); closeFd(in_pipe[1]);
    closeFd(out_pipe[0]); closeFd(out_pipe[1]);
    closeFd(wake_pipe[0]); closeFd(wake_pipe[1]);
    closeFd(exec_pipe[0]); closeFd(exec_pipe[1]);
    return Error::make(ErrorDomain::Mcp, "MCP_PIPE_ERROR", "pipe() failed for MCP stdio server");
  }
  setCloExec(in_pipe[0]); setCloExec(in_pipe[1]);
  setCloExec(out_pipe[0]); setCloExec(out_pipe[1]);
  setCloExec(wake_pipe[0]); setCloExec(wake_pipe[1]);
  setCloExec(exec_pipe[0]); setCloExec(exec_pipe[1]);

  // 在 fork 前完成 argv、合并 envp 及 PATH 候选路径预构造，保证子进程仅执行异步信号安全系统调用
  std::vector<std::string> argv_storage;
  argv_storage.reserve(resolved_args.size() + 1);
  argv_storage.push_back(cmd_res.value());
  for (const auto& a : resolved_args) argv_storage.push_back(a);
  std::vector<char*> argv_ptrs;
  argv_ptrs.reserve(argv_storage.size() + 1);
  for (auto& s : argv_storage) argv_ptrs.push_back(s.data());
  argv_ptrs.push_back(nullptr);

  std::unordered_map<std::string, std::string> env_map;
  if (environ) {
    for (char** p = environ; *p != nullptr; ++p) {
      std::string_view entry(*p);
      const size_t eq = entry.find('=');
      if (eq != std::string_view::npos && eq > 0) {
        env_map[std::string(entry.substr(0, eq))] = std::string(entry.substr(eq + 1));
      }
    }
  }
  for (const auto& [k, v] : resolved_env) {
    env_map[k] = v;
  }
  std::vector<std::string> env_storage;
  env_storage.reserve(env_map.size());
  for (const auto& [k, v] : env_map) {
    env_storage.push_back(k + "=" + v);
  }
  std::vector<char*> env_ptrs;
  env_ptrs.reserve(env_storage.size() + 1);
  for (auto& s : env_storage) env_ptrs.push_back(s.data());
  env_ptrs.push_back(nullptr);

  std::vector<std::string> exec_candidates;
  const std::string& cmd_str = cmd_res.value();
  if (cmd_str.find('/') != std::string::npos) {
    exec_candidates.push_back(cmd_str);
  } else {
    auto pit = env_map.find("PATH");
    const std::string path_env =
        (pit != env_map.end() && !pit->second.empty()) ? pit->second : "/usr/local/bin:/usr/bin:/bin";
    size_t pos = 0;
    while (pos <= path_env.size()) {
      const size_t colon = path_env.find(':', pos);
      std::string dir = (colon == std::string::npos) ? path_env.substr(pos) : path_env.substr(pos, colon - pos);
      if (dir.empty()) dir = ".";
      if (dir.back() == '/') exec_candidates.push_back(dir + cmd_str);
      else exec_candidates.push_back(dir + "/" + cmd_str);
      if (colon == std::string::npos) break;
      pos = colon + 1;
    }
  }
  std::vector<const char*> exec_ptrs;
  exec_ptrs.reserve(exec_candidates.size());
  for (const auto& c : exec_candidates) exec_ptrs.push_back(c.c_str());
  const std::string& cwd_str = cwd_res.value();

  const pid_t pid = ::fork();
  // 父进程立即擦除含敏感凭据的临时环境变量副本
  if (pid != 0) {
    for (auto& s : env_storage) crypto::secureWipeMemory(s.data(), s.size());
    for (auto& [k, v] : env_map) crypto::secureWipeMemory(v.data(), v.size());
  }
  if (pid < 0) {
    const int err_no = errno;
    closeFd(in_pipe[0]); closeFd(in_pipe[1]);
    closeFd(out_pipe[0]); closeFd(out_pipe[1]);
    closeFd(wake_pipe[0]); closeFd(wake_pipe[1]);
    closeFd(exec_pipe[0]); closeFd(exec_pipe[1]);
    return Error::make(ErrorDomain::Mcp, "MCP_SPAWN_FAILED",
                       "fork() failed for MCP stdio server (errno " + std::to_string(err_no) + ")");
  }

  if (pid == 0) {
    (void)::setpgid(0, 0);
    ::dup2(in_pipe[0], STDIN_FILENO);
    ::dup2(out_pipe[1], STDOUT_FILENO);
    if (int devnull = ::open("/dev/null", O_WRONLY); devnull >= 0) {
      ::dup2(devnull, STDERR_FILENO);
      if (devnull > STDERR_FILENO) ::close(devnull);
    }
    ::close(in_pipe[0]); ::close(in_pipe[1]);
    ::close(out_pipe[0]); ::close(out_pipe[1]);
    ::close(wake_pipe[0]); ::close(wake_pipe[1]);
    ::close(exec_pipe[0]);

    if (!cwd_str.empty()) {
      (void)::chdir(cwd_str.c_str());
    }

    int last_err = ENOENT;
    for (const char* cand : exec_ptrs) {
      ::execve(cand, argv_ptrs.data(), env_ptrs.data());
      last_err = errno;
      if (last_err != ENOENT && last_err != ENOTDIR && last_err != EACCES) break;
    }
    [[maybe_unused]] const ssize_t ignored = ::write(exec_pipe[1], &last_err, sizeof(last_err));
    ::_exit(127);
  }

  closeFd(in_pipe[0]);
  closeFd(out_pipe[1]);
  closeFd(exec_pipe[1]);

  int exec_errno = 0;
  const ssize_t exec_n = ::read(exec_pipe[0], &exec_errno, sizeof(exec_errno));
  closeFd(exec_pipe[0]);
  if (exec_n == static_cast<ssize_t>(sizeof(exec_errno))) {
    closeFd(in_pipe[1]);
    closeFd(out_pipe[0]);
    closeFd(wake_pipe[0]);
    closeFd(wake_pipe[1]);
    int st = 0;
    (void)::waitpid(pid, &st, 0);
    return Error::make(ErrorDomain::Mcp, "MCP_SPAWN_FAILED",
                       "Failed to launch MCP stdio process '" + cfg_.command +
                           "' (errno " + std::to_string(exec_errno) + ")");
  }

  auto setNonBlock = [](int fd) {
    const int flags = ::fcntl(fd, F_GETFL, 0);
    if (flags >= 0) (void)::fcntl(fd, F_SETFL, flags | O_NONBLOCK);
  };
  setNonBlock(in_pipe[1]);
  setNonBlock(wake_pipe[0]);
  setNonBlock(wake_pipe[1]);
  sess->pid = pid;
  sess->stdin_fd = in_pipe[1];
  sess->stdout_fd = out_pipe[0];
  sess->wake_read_fd = wake_pipe[0];
  sess->wake_write_fd = wake_pipe[1];
#endif

  // 启动常驻后台读线程：实时解析 stdout JSON-RPC 响应、notifications/tools/list_changed 与断线通知
  std::weak_ptr<McpClient> weak_self = weak_from_this();
  const bool has_shared_owner = !weak_self.expired();
  McpClient* raw_self = this;
  const std::string srv_name = cfg_.name;

  sess->reader_thread = std::thread([sess, weak_self, has_shared_owner, raw_self, srv_name]() {
    auto dispatchLine = [&](std::string_view line) {
      if (line.empty()) return;
      nlohmann::json msg;
      try {
        msg = nlohmann::json::parse(line);
      } catch (...) {
        // 忽略子进程偶发打印到 stdout 的非 JSON 启动日志行
        return;
      }
      if (!msg.is_object()) return;

      // 服务端主动通知（无 id，含 method）
      if (!msg.contains("id") && msg.contains("method") && msg["method"].is_string()) {
        if (msg["method"].get<std::string>() == "notifications/tools/list_changed") {
          if (has_shared_owner) {
            if (auto guard = weak_self.lock()) guard->notifyToolsListChanged();
          } else {
            raw_self->notifyToolsListChanged();
          }
        }
        return;
      }

      // JSON-RPC 响应分发至 pending waiter
      if (!msg.contains("id")) return;
      int64_t rid = -1;
      try {
        if (msg["id"].is_number_integer()) rid = msg["id"].get<int64_t>();
        else if (msg["id"].is_string()) rid = std::stoll(msg["id"].get<std::string>());
        else return;
      } catch (...) {
        return;
      }

      std::lock_guard<std::mutex> lk(sess->mu);
      if (auto it = sess->pending.find(rid); it != sess->pending.end()) {
        it->second->response = std::move(msg);
        it->second->done = true;
        sess->pending.erase(it);
        sess->cv.notify_all();
      }
    };

    std::string read_buf;
    std::string close_reason = "MCP stdio server closed stdout: " + srv_name;
    auto feedStdoutChunk = [&](const char* data, size_t len) -> bool {
      read_buf.append(data, len);
      if (read_buf.size() > kMaxStdioFrameBytes) {
        close_reason = "MCP stdio line exceeded 64 MiB: " + srv_name;
        return false;
      }
      size_t nl = 0;
      while ((nl = read_buf.find('\n')) != std::string::npos) {
        std::string line = read_buf.substr(0, nl);
        read_buf.erase(0, nl + 1);
        if (!line.empty() && line.back() == '\r') line.pop_back();
        dispatchLine(line);
      }
      return true;
    };

#ifdef _WIN32
    HANDLE read_ev = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    char chunk[4096];
    while (!sess->stop_src.stop_requested()) {
      ResetEvent(read_ev);
      OVERLAPPED ov{};
      ov.hEvent = read_ev;
      DWORD got = 0;
      BOOL ok_read = ReadFile(sess->stdout_read, chunk, sizeof(chunk), &got, &ov);
      if (!ok_read) {
        const DWORD err = GetLastError();
        if (err == ERROR_IO_PENDING) {
          HANDLE handles[2] = {read_ev, sess->stop_event};
          const DWORD w = WaitForMultipleObjects(2, handles, FALSE, INFINITE);
          if (w == WAIT_OBJECT_0 + 1 || sess->stop_src.stop_requested()) {
            CancelIoEx(sess->stdout_read, &ov);
            GetOverlappedResult(sess->stdout_read, &ov, &got, TRUE);
            break;
          }
          if (!GetOverlappedResult(sess->stdout_read, &ov, &got, FALSE) || got == 0) {
            if (sess->process && WaitForSingleObject(sess->process, 0) == WAIT_OBJECT_0) {
              close_reason = "MCP stdio process exited unexpectedly: " + srv_name;
            }
            break;
          }
        } else {
          if (sess->process && WaitForSingleObject(sess->process, 0) == WAIT_OBJECT_0) {
            close_reason = "MCP stdio process exited unexpectedly: " + srv_name;
          }
          break;
        }
      } else if (got == 0) {
        break;
      }
      if (!feedStdoutChunk(chunk, got)) break;
    }
    if (read_ev) CloseHandle(read_ev);
#else
    char chunk[4096];
    while (!sess->stop_src.stop_requested()) {
      struct pollfd pfds[2]{{sess->stdout_fd, POLLIN, 0}, {sess->wake_read_fd, POLLIN, 0}};
      const int pr = ::poll(pfds, 2, -1);
      if (pr < 0) {
        if (errno == EINTR) continue;
        close_reason = "poll() failed on MCP stdio stdout: " + srv_name;
        break;
      }
      if ((pfds[1].revents & POLLIN) || sess->stop_src.stop_requested()) break;
      if (pfds[0].revents & (POLLIN | POLLHUP | POLLERR)) {
        const ssize_t n = ::read(sess->stdout_fd, chunk, sizeof(chunk));
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) {
          int status = 0;
          if (sess->pid > 0 && ::waitpid(sess->pid, &status, WNOHANG) > 0) {
            close_reason = "MCP stdio process exited unexpectedly: " + srv_name;
          }
          break;
        }
        if (!feedStdoutChunk(chunk, static_cast<size_t>(n))) break;
      }
    }
#endif

    const bool unexpected = !sess->stop_src.stop_requested();
    {
      std::lock_guard<std::mutex> lk(sess->mu);
      sess->closed = true;
      sess->close_error = close_reason;
      for (auto& [_, w] : sess->pending) {
        w->done = true;
        w->failed = true;
        w->error = close_reason;
      }
      sess->pending.clear();
    }
    sess->cv.notify_all();

    if (unexpected) {
      if (has_shared_owner) {
        if (auto guard = weak_self.lock()) {
          guard->initialized_.store(false, std::memory_order_release);
          guard->notifyTransportClosed(close_reason);
        }
      } else {
        raw_self->initialized_.store(false, std::memory_order_release);
        raw_self->notifyTransportClosed(close_reason);
      }
    }
  });

  stdio_ = std::move(sess);
  return Result<void>::success();
}

Result<void> McpClient::sendStdioNotification(std::string_view method, const nlohmann::json& params) {
  auto started = ensureStdioStarted();
  if (!started) return started.error();

  std::shared_ptr<StdioSession> sess;
  {
    std::lock_guard<std::mutex> lk(stdio_start_mu_);
    sess = stdio_;
  }
  if (!sess) return Error::make(ErrorDomain::Mcp, "MCP_NOT_STARTED", "MCP stdio session unavailable");

  nlohmann::json payload = {
      {"jsonrpc", "2.0"},
      {"method", std::string(method)},
  };
  if (!params.is_null()) payload["params"] = params;
  const std::string line = payload.dump() + "\n";

  std::lock_guard<std::mutex> wlk(sess->write_mu);
#ifdef _WIN32
  const auto st = pipe_io::writeWinPipeBounded(sess->stdin_write, line, effectiveBudgetMs(5'000), {}, &closing_);
#else
  const auto st = pipe_io::writePosixPipeBounded(sess->stdin_fd, line, effectiveBudgetMs(5'000), {}, &closing_);
#endif
  if (st == pipe_io::PipeWriteStatus::Ok) return Result<void>::success();
  if (st == pipe_io::PipeWriteStatus::Cancelled) {
    return Error::make(ErrorDomain::Cancelled, "MCP_CANCELLED", "MCP stdio write cancelled");
  }
  return Error::make(ErrorDomain::Mcp, "MCP_WRITE_FAILED", "Write to MCP stdio stdin failed");
}

Result<nlohmann::json> McpClient::sendStdioJsonRpc(std::string_view method,
                                                   const nlohmann::json& params,
                                                   std::stop_token stop) {
  auto started = ensureStdioStarted();
  if (!started) return started.error();

  std::shared_ptr<StdioSession> sess;
  {
    std::lock_guard<std::mutex> lk(stdio_start_mu_);
    sess = stdio_;
  }
  if (!sess) return Error::make(ErrorDomain::Mcp, "MCP_NOT_STARTED", "MCP stdio session unavailable");

  const int64_t req_id = next_id_.fetch_add(1, std::memory_order_relaxed);
  auto waiter = std::make_shared<StdioSession::PendingWaiter>();
  {
    std::lock_guard<std::mutex> lk(sess->mu);
    if (sess->closed) {
      return Error::make(ErrorDomain::Mcp, "MCP_EOF",
                         sess->close_error.empty() ? "MCP stdio session closed" : sess->close_error);
    }
    sess->pending[req_id] = waiter;
  }

  nlohmann::json payload = {
      {"jsonrpc", "2.0"},
      {"id", req_id},
      {"method", std::string(method)},
      {"params", params},
  };
  const std::string wire = payload.dump() + "\n";
  const int64_t call_timeout_ms = effectiveBudgetMs(toolCallTimeoutMs());

  {
    std::lock_guard<std::mutex> wlk(sess->write_mu);
    const int64_t write_timeout = std::min<int64_t>(call_timeout_ms, 10'000);
#ifdef _WIN32
    const auto st = pipe_io::writeWinPipeBounded(sess->stdin_write, wire, write_timeout, stop, &closing_);
#else
    const auto st = pipe_io::writePosixPipeBounded(sess->stdin_fd, wire, write_timeout, stop, &closing_);
#endif
    if (st != pipe_io::PipeWriteStatus::Ok) {
      {
        std::lock_guard<std::mutex> lk(sess->mu);
        sess->pending.erase(req_id);
      }
      if (st == pipe_io::PipeWriteStatus::Cancelled) {
        return Error::make(ErrorDomain::Cancelled, "MCP_CANCELLED", "MCP stdio write cancelled");
      }
      if (st == pipe_io::PipeWriteStatus::Timeout) {
        return Error::make(ErrorDomain::Mcp, "MCP_WRITE_TIMEOUT",
                           "Timed out writing to MCP stdio stdin (server wedged): " + cfg_.name);
      }
      return Error::make(ErrorDomain::Mcp, "MCP_WRITE_FAILED", "Write to MCP stdio stdin failed");
    }
  }

  std::stop_callback stop_cb(stop, [sess]() {
    {
      std::scoped_lock slk(sess->mu);
    }
    sess->cv.notify_all();
  });

  const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(call_timeout_ms);
  {
    std::unique_lock lk(sess->mu);
    sess->cv.wait_until(lk, deadline, [&]() {
      return waiter->done || stop.stop_requested() || closing_.load(std::memory_order_acquire);
    });
    if (!waiter->done) {
      sess->pending.erase(req_id);
      const bool cancelled = stop.stop_requested() || closing_.load(std::memory_order_acquire);
      lk.unlock();
      nlohmann::json cancel_note = {
          {"jsonrpc", "2.0"},
          {"method", "notifications/cancelled"},
          {"params", {{"requestId", req_id}, {"reason", cancelled ? "cancelled" : "timeout"}}},
      };
      {
        std::lock_guard<std::mutex> wlk(sess->write_mu);
        const std::string cwire = cancel_note.dump() + "\n";
#ifdef _WIN32
        (void)pipe_io::writeWinPipeBounded(sess->stdin_write, cwire, 500, {}, &closing_);
#else
        (void)pipe_io::writePosixPipeBounded(sess->stdin_fd, cwire, 500, {}, &closing_);
#endif
      }
      if (cancelled) {
        return Error::make(ErrorDomain::Cancelled, "MCP_CANCELLED", "MCP stdio request cancelled");
      }
      return Error::make(ErrorDomain::Mcp, "MCP_TIMEOUT",
                         "Timed out waiting for MCP stdio response from " + cfg_.name);
    }
  }

  if (waiter->failed) {
    return Error::make(ErrorDomain::Mcp, "MCP_EOF", waiter->error);
  }
  const auto& resp = waiter->response;
  if (resp.contains("error") && resp["error"].is_object()) {
    const auto& err = resp["error"];
    return Error::make(ErrorDomain::Mcp, "MCP_RPC_ERROR",
                       err.contains("message") && err["message"].is_string()
                           ? err["message"].get<std::string>()
                           : "Unknown MCP RPC error");
  }
  return resp.contains("result") ? resp["result"] : nlohmann::json::object();
}

}  // namespace dsh::proto
