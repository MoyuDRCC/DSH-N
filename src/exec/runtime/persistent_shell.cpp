#include "exec/runtime/persistent_shell.h"

#include "exec/runtime/sandbox_runner.h"

#include "base/crypto.h"
#include "base/utf.h"
#include "exec/runtime/child_environment.h"
#include "exec/runtime/shell_probe.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <thread>

#if defined(_WIN32)
#  include <windows.h>
#else
#  include <csignal>
#  include <cstdlib>
#  include <fcntl.h>
#  include <pty.h>
#  include <sys/wait.h>
#  include <unistd.h>
#  include <vector>
extern char** environ;
#endif

namespace dsh::exec {

namespace {

// 剥离伪终端输出的 ANSI/VT 控制序列（保留纯文本换行与退格语义）
std::string stripAnsiSequences(std::string_view raw) {
  std::string out;
  out.reserve(raw.size());
  size_t i = 0;
  while (i < raw.size()) {
    const unsigned char c = static_cast<unsigned char>(raw[i]);
    if (c == 0x1B) {
      ++i;
      if (i >= raw.size()) break;
      const char next = raw[i];
      if (next == '[') {
        ++i;
        while (i < raw.size()) {
          const unsigned char f = static_cast<unsigned char>(raw[i++]);
          if (f >= 0x40 && f <= 0x7E) break;
        }
      } else if (next == ']') {
        ++i;
        while (i < raw.size()) {
          if (raw[i] == '\x07') {
            ++i;
            break;
          }
          if (raw[i] == '\x1B' && i + 1 < raw.size() && raw[i + 1] == '\\') {
            i += 2;
            break;
          }
          ++i;
        }
      } else {
        ++i;
      }
      continue;
    }
    if (c == '\r') {
      if (i + 1 < raw.size() && raw[i + 1] == '\n') {
        ++i;
        continue;
      }
      out.push_back('\n');
      ++i;
      continue;
    }
    if (c < 0x20 && c != '\n' && c != '\t') {
      ++i;
      continue;
    }
    out.push_back(static_cast<char>(c));
    ++i;
  }
  return utf::normalizePipeBytesToUtf8(out);
}

std::string trimWhitespace(std::string s) {
  while (!s.empty() && (s.front() == ' ' || s.front() == '\t' || s.front() == '\r' || s.front() == '\n')) {
    s.erase(s.begin());
  }
  while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r' || s.back() == '\n')) {
    s.pop_back();
  }
  return s;
}

// 将 PowerShell 命令转义为单行双引号字面量，供 Invoke-Expression 在当前持久作用域内执行（避免多行回显污染输出）
std::string quoteForPwshDoubleString(std::string_view value) {
  std::string out;
  out.reserve(value.size() + 16);
  for (char c : value) {
    switch (c) {
      case '`': out += "``"; break;
      case '"': out += "`\""; break;
      case '$': out += "`$"; break;
      case '\r': break;
      case '\n': out += "`n"; break;
      case '\x1b': out += "`e"; break;
      default: out.push_back(c); break;
    }
  }
  return out;
}

// 将 POSIX bash 命令转义为单行 ANSI-C $'...' 字面量
std::string quoteForBashAnsiC(std::string_view value) {
  std::string out = "$'";
  out.reserve(value.size() + 16);
  for (char c : value) {
    switch (c) {
      case '\\': out += "\\\\"; break;
      case '\'': out += "\\'"; break;
      case '\r': out += "\\r"; break;
      case '\n': out += "\\n"; break;
      default: out.push_back(c); break;
    }
  }
  out.push_back('\'');
  return out;
}

}  // namespace

struct PersistentShellManager::ImplSession {
  std::string id;
  std::string owner_session_id;
  ShellKind shell_kind = ShellKind::PosixBash;
  agent::SandboxMode sandbox_mode = agent::SandboxMode::DangerFullAccess;
  std::mutex io_mu;
  std::mutex write_mu;
  bool exec_busy = false;
  std::condition_variable cv;

  std::string cwd;
  std::string workspace_root;
  std::string last_command;
  std::string clean_buffer;
  uint64_t base_offset = 0;
  std::unordered_map<std::string, uint64_t> read_cursors;

  std::atomic<bool> alive{false};
  std::atomic<bool> closing{false};
  std::atomic<uint8_t> control_owner{static_cast<uint8_t>(ShellControlOwner::Agent)};
  int exit_code = 0;
  std::thread reader_thread;

#if defined(_WIN32)
  HPCON hpcon = nullptr;
  std::filesystem::path sandbox_temp_dir;  // workspace-write 会话私有临时目录（会话结束回收 ACL 并删除）
  HANDLE pipe_in_write = INVALID_HANDLE_VALUE;
  HANDLE pipe_out_read = INVALID_HANDLE_VALUE;
  HANDLE h_process = INVALID_HANDLE_VALUE;
  HANDLE h_thread = INVALID_HANDLE_VALUE;
  HANDLE h_job = nullptr;
#else
  int master_fd = -1;
  pid_t child_pid = -1;
#endif

  ~ImplSession() { closeNow(); }

  bool writeRaw(std::string_view data) {
    if (data.empty() || !alive.load(std::memory_order_acquire)) return false;
    std::scoped_lock lk(write_mu);
#if defined(_WIN32)
    if (pipe_in_write == INVALID_HANDLE_VALUE) return false;
    DWORD written = 0;
    return ::WriteFile(pipe_in_write, data.data(), static_cast<DWORD>(data.size()), &written, nullptr) != FALSE;
#else
    if (master_fd < 0) return false;
    return ::write(master_fd, data.data(), data.size()) >= 0;
#endif
  }

  void appendCleanChunk(std::string_view raw_bytes) {
#if defined(_WIN32)
    // ConPTY 下部分控制台程序在启动时发送 DSR 光标查询 \x1b[6n，立即回写 \x1b[1;1R 防止阻塞
    if (raw_bytes.find("\x1b[6n") != std::string_view::npos) {
      (void)writeRaw("\x1b[1;1R");
    }
#endif
    const std::string cleaned = stripAnsiSequences(raw_bytes);
    if (cleaned.empty()) return;
    {
      std::scoped_lock lk(io_mu);
      clean_buffer.append(cleaned);
      // 采用 2 倍高水位滞回裁剪，将头部 memmove 摊销至 O(1)/字节
      static constexpr size_t kMaxCleanBufferBytes = 512u * 1024u;
      if (clean_buffer.size() > 2u * kMaxCleanBufferBytes) {
        size_t drop = clean_buffer.size() - kMaxCleanBufferBytes;
        // 跳过 UTF-8 续字节（10xxxxxx），避免截断在多字节码点中间
        while (drop < clean_buffer.size() &&
               (static_cast<unsigned char>(clean_buffer[drop]) & 0xC0u) == 0x80u) {
          ++drop;
        }
        clean_buffer.erase(0, drop);
        base_offset += drop;
      }
    }
    cv.notify_all();
  }

  uint64_t currentEndOffsetLocked() const noexcept {
    return base_offset + clean_buffer.size();
  }

  std::string sliceFromLocked(uint64_t from_offset) const {
    if (from_offset <= base_offset) return clean_buffer;
    const uint64_t end = currentEndOffsetLocked();
    if (from_offset >= end) return {};
    return clean_buffer.substr(static_cast<size_t>(from_offset - base_offset));
  }

  void closeNow() {
    if (closing.exchange(true, std::memory_order_acq_rel)) return;
    alive.store(false, std::memory_order_release);
#if defined(_WIN32)
    // 严格遵守 Windows ConPTY 关闭次序：先通过 Job Object 终结整个进程树并保持 reader_thread 排空管道，再调用 ClosePseudoConsole
    if (h_job != nullptr) {
      ::TerminateJobObject(h_job, 0);
    }
    if (h_process != INVALID_HANDLE_VALUE) {
      ::TerminateProcess(h_process, 0);
      ::WaitForSingleObject(h_process, 500);
      DWORD ec = 0;
      if (::GetExitCodeProcess(h_process, &ec)) {
        std::scoped_lock lk(io_mu);
        exit_code = static_cast<int>(ec);
      }
    }
    {
      std::scoped_lock lk(write_mu);
      if (pipe_in_write != INVALID_HANDLE_VALUE) {
        ::CloseHandle(pipe_in_write);
        pipe_in_write = INVALID_HANDLE_VALUE;
      }
    }
    if (hpcon != nullptr) {
      ::ClosePseudoConsole(hpcon);
      hpcon = nullptr;
    }
    if (reader_thread.joinable()) {
      if (reader_thread.get_id() == std::this_thread::get_id()) {
        reader_thread.detach();
      } else {
        reader_thread.join();
      }
    }
    if (pipe_out_read != INVALID_HANDLE_VALUE) {
      ::CloseHandle(pipe_out_read);
      pipe_out_read = INVALID_HANDLE_VALUE;
    }
    if (h_process != INVALID_HANDLE_VALUE) {
      ::CloseHandle(h_process);
      h_process = INVALID_HANDLE_VALUE;
    }
    if (h_thread != INVALID_HANDLE_VALUE) {
      ::CloseHandle(h_thread);
      h_thread = INVALID_HANDLE_VALUE;
    }
    if (h_job != nullptr) {
      ::CloseHandle(h_job);
      h_job = nullptr;
    }
    if (!sandbox_temp_dir.empty()) {
      cleanupWinSandboxTempDir(sandbox_temp_dir);
      sandbox_temp_dir.clear();
    }
#else
    if (master_fd >= 0) {
      ::close(master_fd);
      master_fd = -1;
    }
    if (child_pid > 0) {
      ::kill(child_pid, SIGKILL);
      int st = 0;
      ::waitpid(child_pid, &st, 0);
      if (WIFEXITED(st)) {
        std::scoped_lock lk(io_mu);
        exit_code = WEXITSTATUS(st);
      }
      child_pid = -1;
    }
    if (reader_thread.joinable()) {
      if (reader_thread.get_id() == std::this_thread::get_id()) {
        reader_thread.detach();
      } else {
        reader_thread.join();
      }
    }
#endif
    cv.notify_all();
  }
};

PersistentShellManager& PersistentShellManager::shared() {
  static PersistentShellManager inst;
  return inst;
}

PersistentShellManager::~PersistentShellManager() {
  shutdownAll();
}

Result<std::string> PersistentShellManager::openSession(std::string_view owner_session_id,
                                                        std::string_view initial_cwd,
                                                        agent::SandboxMode sandbox_mode,
                                                        std::string_view workspace_root,
                                                        const std::vector<std::string>& extra_writable_dirs,
                                                        const std::vector<std::string>& extra_readonly_subpaths) {
#if !defined(_WIN32)
  // Linux/macOS 本地沙箱 provider 仅占位：受限模式没有本平台可用的 PTY 约束实现，明确拒绝、绝不裸跑。
  if (sandbox_mode != agent::SandboxMode::DangerFullAccess) {
    return Error::make(ErrorDomain::Sandbox, "SANDBOX_UNAVAILABLE",
                       "local persistent PTY confinement is not implemented on this platform; refusing to run unconfined under sandbox mode \"" +
                           std::string(agent::sandboxModeName(sandbox_mode)) + "\"");
  }
#endif

  std::error_code ec;
  std::filesystem::path start_dir = initial_cwd.empty()
                                        ? std::filesystem::current_path(ec)
                                        : std::filesystem::path(utf::utf8ToWide(initial_cwd));
  if (start_dir.empty() || !std::filesystem::is_directory(start_dir, ec)) {
    start_dir = std::filesystem::current_path(ec);
  }

  // workspace-write 的唯一可写根：显式传入的会话工作区根；缺省时退化为启动目录（较窄但绝不放大权限）。
  std::filesystem::path workspace_base = start_dir;
  if (!workspace_root.empty()) {
    workspace_base = std::filesystem::path(utf::utf8ToWide(workspace_root));
    const auto canon_ws = std::filesystem::weakly_canonical(workspace_base, ec);
    if (!ec && !canon_ws.empty()) workspace_base = canon_ws;
  }

  auto sess = std::make_shared<ImplSession>();
  sess->owner_session_id = std::string(owner_session_id);
  sess->cwd = utf::wideToUtf8(start_dir.wstring());
  sess->workspace_root = utf::wideToUtf8(workspace_base.wstring());
  const auto& host_sh = detectHostShellRuntime();
  sess->shell_kind = host_sh.kind;
  sess->sandbox_mode = sandbox_mode;

#if defined(_WIN32)
  // 受限模式：与普通沙箱进程共用限制令牌/ACL；read-only 无写授权，workspace-write 仅授权工作区与会话私有临时目录。
  HANDLE restricted_token = nullptr;
  struct TokenCloser {
    HANDLE h = nullptr;
    ~TokenCloser() {
      if (h != nullptr) ::CloseHandle(h);
    }
  } token_closer;
  if (sandbox_mode != agent::SandboxMode::DangerFullAccess) {
    if (sandbox_mode == agent::SandboxMode::WorkspaceWrite) {
      wchar_t sys_tmp[MAX_PATH]{};
      ::GetTempPathW(MAX_PATH, sys_tmp);
      sess->sandbox_temp_dir = std::filesystem::path(sys_tmp) / L"dsh-sandbox-temp" /
                               utf::utf8ToWide("pty-" + crypto::randomUuidV4());
    }
    auto token = prepareWinRestrictedProcessToken(sandbox_mode, workspace_base, sess->sandbox_temp_dir,
                                                  extra_writable_dirs, extra_readonly_subpaths);
    if (!token) return token.error();
    restricted_token = static_cast<HANDLE>(token.value());
    token_closer.h = restricted_token;
  }

  HANDLE pty_in_read = INVALID_HANDLE_VALUE;
  HANDLE pty_out_write = INVALID_HANDLE_VALUE;
  if (!::CreatePipe(&pty_in_read, &sess->pipe_in_write, nullptr, 0) ||
      !::CreatePipe(&sess->pipe_out_read, &pty_out_write, nullptr, 0)) {
    if (pty_in_read != INVALID_HANDLE_VALUE) ::CloseHandle(pty_in_read);
    if (pty_out_write != INVALID_HANDLE_VALUE) ::CloseHandle(pty_out_write);
    return Error::make(ErrorDomain::Io, "PTY_PIPE_FAILED", "Failed creating ConPTY pipes");
  }

  const COORD size{200, 50};
  const HRESULT hr = ::CreatePseudoConsole(size, pty_in_read, pty_out_write, 0, &sess->hpcon);
  ::CloseHandle(pty_in_read);
  ::CloseHandle(pty_out_write);
  if (FAILED(hr)) {
    return Error::make(ErrorDomain::Io, "CONPTY_CREATE_FAILED",
                       "CreatePseudoConsole failed with HRESULT=" + std::to_string(hr));
  }

  SIZE_T attr_size = 0;
  ::InitializeProcThreadAttributeList(nullptr, 1, 0, &attr_size);
  std::vector<uint8_t> attr_buf(attr_size);
  auto* attr_list = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(attr_buf.data());
  if (!::InitializeProcThreadAttributeList(attr_list, 1, 0, &attr_size) ||
      !::UpdateProcThreadAttribute(attr_list, 0, PROC_THREAD_ATTRIBUTE_PSEUDOCONSOLE,
                                   sess->hpcon, sizeof(HPCON), nullptr, nullptr)) {
    if (attr_list) ::DeleteProcThreadAttributeList(attr_list);
    return Error::make(ErrorDomain::Io, "CONPTY_ATTR_FAILED", "Failed attaching PROC_THREAD_ATTRIBUTE_PSEUDOCONSOLE");
  }

  std::wstring cmdline = (host_sh.kind == ShellKind::Cmd)
                             ? L"cmd.exe /Q"
                             : (L"\"" + utf::utf8ToWide(host_sh.executable_path) + L"\"" +
                                L" -NoLogo -NoProfile -ExecutionPolicy Bypass -NoExit -Command "
                                L"\"Remove-Module PSReadLine -ErrorAction SilentlyContinue; function prompt { ' ' }\"");

  // 统一子进程环境：只继承净化后的宿主变量，并显式声明持久 Shell 的 DSH_* 身份与终端变量。
  ChildEnvEntries explicit_env{
      {"DSH_SHELL", "1"},
      {"DSH_SESSION_ID", std::string(owner_session_id)},
      {"NO_COLOR", "1"},
      {"PAGER", "cat"},
      {"GIT_PAGER", "cat"},
  };
  if (sandbox_mode == agent::SandboxMode::WorkspaceWrite && !sess->sandbox_temp_dir.empty()) {
    const std::string temp_utf8 = utf::wideToUtf8(sess->sandbox_temp_dir.wstring());
    explicit_env.emplace_back("TEMP", temp_utf8);
    explicit_env.emplace_back("TMP", temp_utf8);
  }
  std::vector<wchar_t> env_block = buildChildEnvironmentBlock(explicit_env);

  std::wstring desktop_name = L"WinSta0\\Default";
  {
    wchar_t winsta[128]{};
    wchar_t desk[128]{};
    DWORD needed_bytes = 0;
    const bool has_ws = ::GetProcessWindowStation() != nullptr &&
                        ::GetUserObjectInformationW(::GetProcessWindowStation(), UOI_NAME, winsta, sizeof(winsta), &needed_bytes);
    const bool has_dk = ::GetThreadDesktop(::GetCurrentThreadId()) != nullptr &&
                        ::GetUserObjectInformationW(::GetThreadDesktop(::GetCurrentThreadId()), UOI_NAME, desk, sizeof(desk), &needed_bytes);
    if (has_ws && winsta[0] != L'\0' && std::wstring_view(winsta) != L"WinSta0" && has_dk && desk[0] != L'\0') {
      desktop_name = std::wstring(winsta) + L"\\" + desk;
    }
  }

  STARTUPINFOEXW si{};
  si.StartupInfo.cb = sizeof(STARTUPINFOEXW);
  si.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
  si.StartupInfo.lpDesktop = desktop_name.data();
  si.StartupInfo.hStdInput = nullptr;
  si.StartupInfo.hStdOutput = nullptr;
  si.StartupInfo.hStdError = nullptr;
  si.lpAttributeList = attr_list;
  PROCESS_INFORMATION pi{};
  const std::wstring cwd_w = start_dir.wstring();

  HANDLE h_job = ::CreateJobObjectW(nullptr, nullptr);
  if (h_job != nullptr) {
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION jeli{};
    jeli.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    ::SetInformationJobObject(h_job, JobObjectExtendedLimitInformation, &jeli, sizeof(jeli));
  }

  BOOL spawned = FALSE;
  DWORD spawn_err = 0;
  if (restricted_token == nullptr) {
    spawned = ::CreateProcessW(nullptr, cmdline.data(), nullptr, nullptr, FALSE,
                               EXTENDED_STARTUPINFO_PRESENT | CREATE_SUSPENDED | CREATE_UNICODE_ENVIRONMENT,
                               env_block.data(), cwd_w.c_str(), &si.StartupInfo, &pi);
    spawn_err = ::GetLastError();
  } else {
    // 受限令牌 + 同一受限 Token/ACL 边界启动 ConPTY 子进程（伪控制台由父进程注入，低完整性进程无需自建 conhost）。
    spawned = ::CreateProcessAsUserW(restricted_token, nullptr, cmdline.data(), nullptr, nullptr, FALSE,
                                     EXTENDED_STARTUPINFO_PRESENT | CREATE_SUSPENDED | CREATE_UNICODE_ENVIRONMENT,
                                     env_block.data(), cwd_w.c_str(), &si.StartupInfo, &pi);
    spawn_err = ::GetLastError();
  }
  ::DeleteProcThreadAttributeList(attr_list);

  if (!spawned) {
    if (h_job != nullptr) ::CloseHandle(h_job);
    return Error::make(ErrorDomain::Io, "CONPTY_SPAWN_FAILED",
                       "CreateProcess for ConPTY shell failed: win32=" + std::to_string(spawn_err));
  }

  if (h_job != nullptr) {
    if (!::AssignProcessToJobObject(h_job, pi.hProcess)) {
      ::CloseHandle(h_job);
      h_job = nullptr;
    }
  }
  ::ResumeThread(pi.hThread);

  sess->h_job = h_job;
  sess->h_process = pi.hProcess;
  sess->h_thread = pi.hThread;
  sess->alive.store(true, std::memory_order_release);
  std::weak_ptr<ImplSession> weak_sess = sess;
  const HANDLE read_pipe = sess->pipe_out_read;
  sess->reader_thread = std::thread([weak_sess, read_pipe]() {
    char buf[4096];
    DWORD n = 0;
    while (true) {
      if (!::ReadFile(read_pipe, buf, sizeof(buf), &n, nullptr) || n == 0) break;
      auto s = weak_sess.lock();
      if (!s) break;
      s->appendCleanChunk(std::string_view(buf, n));
    }
    if (auto s = weak_sess.lock()) {
      if (s->h_process != INVALID_HANDLE_VALUE) {
        DWORD ec = 0;
        if (::GetExitCodeProcess(s->h_process, &ec) && ec != STILL_ACTIVE) {
          std::scoped_lock lk(s->io_mu);
          s->exit_code = static_cast<int>(ec);
        }
      }
      s->alive.store(false, std::memory_order_release);
      s->cv.notify_all();
    }
  });
#else
  // 子进程不继承宿主敏感变量：fork 前先算好净化后的环境集合，避免多线程 fork 后子进程内再分配。
  const ChildEnvEntries sanitized_env = buildChildEnvironment({{"DSH_SHELL", "1"},
                                                                {"DSH_SESSION_ID", std::string(owner_session_id)},
                                                                {"NO_COLOR", "1"},
                                                                {"PAGER", "cat"},
                                                                {"GIT_PAGER", "cat"}});
  // fork 后子进程只做 async-signal-safe 的事：环境在 fork 前拼成 NAME=VALUE 与 envp，子进程直接替换 environ 指针。
  std::vector<std::string> env_storage;
  env_storage.reserve(sanitized_env.size() + 2);
  for (const auto& [name, value] : sanitized_env) env_storage.push_back(name + "=" + value);
  env_storage.push_back("PS1=");
  env_storage.push_back("TERM=xterm-256color");
  std::vector<char*> envp;
  envp.reserve(env_storage.size() + 1);
  for (auto& s : env_storage) envp.push_back(s.data());
  envp.push_back(nullptr);
  int master = -1;
  pid_t pid = ::forkpty(&master, nullptr, nullptr, nullptr);
  if (pid < 0) {
    return Error::make(ErrorDomain::Io, "FORKPTY_FAILED", "forkpty failed");
  }
  if (pid == 0) {
    (void)::chdir(sess->cwd.c_str());
    // 不再 unsetenv/setenv（多线程 fork 后可能死锁）：直接换 environ 指针后 exec
    ::environ = envp.data();
    ::execlp("bash", "bash", "--noprofile", "--norc", "+o", "history", nullptr);
    ::_exit(127);
  }
  sess->master_fd = master;
  sess->child_pid = pid;
  sess->alive.store(true, std::memory_order_release);
  std::weak_ptr<ImplSession> weak_sess = sess;
  sess->reader_thread = std::thread([weak_sess, master]() {
    char buf[4096];
    while (true) {
      const ssize_t n = ::read(master, buf, sizeof(buf));
      if (n <= 0) break;
      auto s = weak_sess.lock();
      if (!s || s->closing.load(std::memory_order_acquire)) break;
      s->appendCleanChunk(std::string_view(buf, static_cast<size_t>(n)));
    }
    if (auto s = weak_sess.lock()) {
      s->alive.store(false, std::memory_order_release);
      s->cv.notify_all();
    }
  });
#endif

  std::string id;
  {
    std::scoped_lock lk(mu_);
    id = "pty-" + std::to_string(++next_id_);
    sess->id = id;
    sessions_[id] = sess;
  }
  return id;
}

Result<std::string> PersistentShellManager::ensureDefaultForSession(std::string_view owner_session_id,
                                                                    std::string_view initial_cwd,
                                                                    agent::SandboxMode sandbox_mode,
                                                                    std::string_view workspace_root,
                                                                    const std::vector<std::string>& extra_writable_dirs,
                                                                    const std::vector<std::string>& extra_readonly_subpaths) {
  // 工作区根规范化后参与复用判定：切换工作区/树时不能沿用旧 ACL 授权的持久 Shell。
  std::string normalized_ws;
  if (!workspace_root.empty()) {
    std::error_code ec;
    const std::filesystem::path raw(utf::utf8ToWide(workspace_root));
    const auto canon = std::filesystem::weakly_canonical(raw, ec);
    normalized_ws = utf::wideToUtf8((ec || canon.empty() ? raw : canon).wstring());
  }
  std::shared_ptr<ImplSession> stale_to_close;
  {
    std::scoped_lock lk(mu_);
    auto it = default_by_owner_.find(std::string(owner_session_id));
    if (it != default_by_owner_.end()) {
      auto sit = sessions_.find(it->second);
      if (sit != sessions_.end() && sit->second->alive.load(std::memory_order_acquire)) {
        // 沙箱模式变更（尤其是降权至 read-only / workspace-write）时严禁复用高权限旧 ConPTY，立即销毁重建或回退受限沙箱
        if (sit->second->sandbox_mode == sandbox_mode &&
            (normalized_ws.empty() || sit->second->workspace_root == normalized_ws)) {
          return it->second;
        }
        stale_to_close = std::move(sit->second);
        sessions_.erase(sit);
        default_by_owner_.erase(it);
      }
    }
  }
  if (stale_to_close) stale_to_close->closeNow();
  auto opened = openSession(owner_session_id, initial_cwd, sandbox_mode, workspace_root,
                            extra_writable_dirs, extra_readonly_subpaths);
  if (!opened) return opened.error();
  std::shared_ptr<ImplSession> duplicate_to_close;
  std::string winner_id = opened.value();
  {
    std::scoped_lock lk(mu_);
    auto it = default_by_owner_.find(std::string(owner_session_id));
    if (it != default_by_owner_.end()) {
      auto sit = sessions_.find(it->second);
      if (sit != sessions_.end() && sit->second->alive.load(std::memory_order_acquire)) {
        winner_id = it->second;
        if (auto dup = sessions_.find(opened.value()); dup != sessions_.end()) {
          duplicate_to_close = std::move(dup->second);
          sessions_.erase(dup);
        }
      } else {
        default_by_owner_[std::string(owner_session_id)] = winner_id;
      }
    } else {
      default_by_owner_[std::string(owner_session_id)] = winner_id;
    }
  }
  if (duplicate_to_close) duplicate_to_close->closeNow();
  return winner_id;
}

Result<PersistentShellExecResult> PersistentShellManager::execCommand(std::string_view term_id,
                                                                      std::string_view command,
                                                                      int64_t timeout_ms,
                                                                      std::stop_token stop) {
  std::shared_ptr<ImplSession> sess;
  {
    std::scoped_lock lk(mu_);
    auto it = sessions_.find(std::string(term_id));
    if (it == sessions_.end()) {
      return Error::make(ErrorDomain::Tool, "TERMINAL_NOT_FOUND", "Unknown terminal id: " + std::string(term_id));
    }
    sess = it->second;
  }
  if (!sess->alive.load(std::memory_order_acquire)) {
    return Error::make(ErrorDomain::Tool, "TERMINAL_EXITED", "Persistent terminal has already exited");
  }

  // 在持锁前注册带锁 stop_callback：排队获取终端执行权与等待命令完成共用同一无丢唤醒通道
  std::stop_callback stop_cb(stop, [&sess]() {
    {
      std::scoped_lock slk(sess->io_mu);
    }
    sess->cv.notify_all();
  });
  {
    std::unique_lock lk(sess->io_mu);
    sess->cv.wait(lk, [&]() {
      return !sess->exec_busy || !sess->alive.load(std::memory_order_acquire) || stop.stop_requested();
    });
    if (stop.stop_requested()) {
      return Error::make(ErrorDomain::Cancelled, "TERMINAL_CANCELLED", "Command cancelled before execution");
    }
    if (!sess->alive.load(std::memory_order_acquire)) {
      return Error::make(ErrorDomain::Tool, "TERMINAL_EXITED", "Persistent terminal has already exited");
    }
    sess->exec_busy = true;
  }
  struct ExecBusyGuard {
    std::shared_ptr<ImplSession> s;
    ~ExecBusyGuard() {
      std::scoped_lock slk(s->io_mu);
      s->exec_busy = false;
      s->cv.notify_all();
    }
  } exec_guard{sess};

  const std::string short_id = crypto::randomUuidV4().substr(0, 8);
  const std::string start_token = "__DSH_BEGIN_" + short_id + "__";
  const std::string token = "__DSH_DONE_" + short_id + "__";
  uint64_t start_off = 0;
  {
    std::scoped_lock lk(sess->io_mu);
    sess->last_command = std::string(command);
    start_off = sess->currentEndOffsetLocked();
  }

  // 在单行包装命令中拆分起止哨兵字面量，使终端输入回显绝不会包含完整拼接后的 token，截取起止哨兵之间即可得到纯净命令输出
  std::string payload;
  if (sess->shell_kind == ShellKind::Cmd) {
    payload = "set \"__dsh_t=" + short_id + "\" & echo.__DSH_BEGIN_%__dsh_t%__\r\n" +
              std::string(command) +
              "\r\necho.__DSH_DONE_%__dsh_t%__:%ERRORLEVEL%:%CD%\r\n";
  } else if (sess->shell_kind == ShellKind::Pwsh7 || sess->shell_kind == ShellKind::PowerShell5) {
    const std::string body = quoteForPwshDoubleString(command);
    // 只读受限模式下 pwsh 处于 ConstrainedLanguage：不能调用 [Console] 等非核心类型的方法；
    // 哨兵改用 Write-Output（两种语言模式均可用），其余只用变量赋值、字符串拼接与 Get-Location。
    payload = "Write-Output ('__DSH_BEGIN_' + '" + short_id +
              "__'); $global:LASTEXITCODE = $null; $__s = 1; try { Invoke-Expression \"" + body +
              "\"; $__ok = $? } catch { Write-Output $_; $__ok = $false }; "
              "if ($null -ne $global:LASTEXITCODE) { $__s = [int]$global:LASTEXITCODE } "
              "else { $__s = if ($__ok) { 0 } else { 1 } }; "
              "Write-Output (\"`n__DSH_DONE_\" + '" + short_id + "__:' + $__s + ':' + (Get-Location).Path)\r\n";
  } else {
    payload = "printf '__DSH_BEGIN_%s__\\n' '" + short_id + "'; eval -- " + quoteForBashAnsiC(command) +
              "; __ec=$?; printf '\\n__DSH_DONE_%s__:%d:%s\\n' '" + short_id + "' \"$__ec\" \"$PWD\"\n";
  }

  if (!sess->writeRaw(payload)) {
    return Error::make(ErrorDomain::Io, "TERMINAL_WRITE_FAILED", "Failed writing command to persistent terminal");
  }

  const auto deadline = std::chrono::steady_clock::now() +
                        std::chrono::milliseconds(std::clamp<int64_t>(timeout_ms, 50, 600'000));

  const std::string done_marker = token + ":";
  const uint64_t marker_overlap = done_marker.size() > 1 ? static_cast<uint64_t>(done_marker.size() - 1) : 0;
  uint64_t scanned_offset = start_off;

  std::string delta;
  size_t marker_pos = std::string::npos;
  size_t line_end = std::string::npos;
  bool timed_out = false;

  {
    std::unique_lock lk(sess->io_mu);
    while (true) {
      // 仅扫描新增字节区间，避免每次输出块到达都拷贝并全量扫描整个 clean_buffer
      const uint64_t base = sess->base_offset;
      const uint64_t end = sess->currentEndOffsetLocked();
      const uint64_t search_from = std::max(scanned_offset, base);
      if (search_from < end) {
        const size_t rel_from = static_cast<size_t>(search_from - base);
        const size_t pos = sess->clean_buffer.find(done_marker, rel_from);
        if (pos != std::string::npos) {
          const size_t after = pos + done_marker.size();
          const size_t nl = sess->clean_buffer.find('\n', after);
          if (nl != std::string::npos) {
            const uint64_t effective_start = std::max(start_off, base);
            const size_t slice_start = static_cast<size_t>(effective_start - base);
            delta = sess->clean_buffer.substr(slice_start);
            marker_pos = pos - slice_start;
            line_end = nl - slice_start;
            break;
          }
          // 结束哨兵前缀已到达但行尾换行符尚未到达，下次从哨兵起始偏移继续检查
          scanned_offset = base + pos;
        } else if (end > marker_overlap && end - marker_overlap > scanned_offset) {
          // 保留 done_marker.size()-1 字节重叠窗口，防止跨块边界拆分的哨兵漏检
          scanned_offset = end - marker_overlap;
        }
      }
      if (!sess->alive.load(std::memory_order_acquire) || stop.stop_requested()) {
        delta = sess->sliceFromLocked(start_off);
        break;
      }
      if (sess->cv.wait_until(lk, deadline) == std::cv_status::timeout) {
        timed_out = true;
        delta = sess->sliceFromLocked(start_off);
        break;
      }
    }
  }

  if (stop.stop_requested() || timed_out) {
    (void)sess->writeRaw("\x03");
    PersistentShellExecResult r;
    r.exit_code = -1;
    r.output = trimWhitespace(delta);
    {
      std::scoped_lock lk(sess->io_mu);
      r.cwd = sess->cwd;
    }
    r.timed_out = timed_out;
    return r;
  }

  PersistentShellExecResult res;
  {
    std::scoped_lock lk(sess->io_mu);
    res.cwd = sess->cwd;
  }
  if (marker_pos != std::string::npos && line_end != std::string::npos) {
    const std::string meta = delta.substr(marker_pos + token.size() + 1, line_end - (marker_pos + token.size() + 1));
    const size_t colon = meta.find(':');
    if (colon != std::string::npos) {
      try {
        res.exit_code = std::stoi(meta.substr(0, colon));
      } catch (...) {
        res.exit_code = 0;
      }
      const std::string new_cwd = trimWhitespace(meta.substr(colon + 1));
      if (!new_cwd.empty()) {
        std::scoped_lock lk(sess->io_mu);
        sess->cwd = new_cwd;
        res.cwd = new_cwd;
      }
    }
    delta.erase(marker_pos);
  }
  if (const size_t begin_pos = delta.rfind(start_token); begin_pos != std::string::npos) {
    size_t after_begin = begin_pos + start_token.size();
    if (after_begin < delta.size() && delta[after_begin] == '\n') ++after_begin;
    delta.erase(0, after_begin);
  }
  res.output = trimWhitespace(std::move(delta));
  return res;
}

Result<void> PersistentShellManager::sendInput(std::string_view term_id,
                                               std::string_view input,
                                               bool append_newline) {
  std::shared_ptr<ImplSession> sess;
  {
    std::scoped_lock lk(mu_);
    auto it = sessions_.find(std::string(term_id));
    if (it == sessions_.end()) {
      return Error::make(ErrorDomain::Tool, "TERMINAL_NOT_FOUND", "Unknown terminal id: " + std::string(term_id));
    }
    sess = it->second;
  }
  {
    std::scoped_lock lk(sess->io_mu);
    sess->last_command = std::string(input);
  }
  std::string data(input);
  if (append_newline) {
#if defined(_WIN32)
    data.append("\r\n");
#else
    data.push_back('\n');
#endif
  }
  if (!sess->writeRaw(data)) {
    return Error::make(ErrorDomain::Io, "TERMINAL_WRITE_FAILED", "Failed sending input to terminal");
  }
  return Result<void>::success();
}

Result<PersistentShellReadResult> PersistentShellManager::readOutput(std::string_view term_id,
                                                                     uint64_t& io_cursor,
                                                                     int64_t wait_ms,
                                                                     std::stop_token stop) {
  std::shared_ptr<ImplSession> sess;
  {
    std::scoped_lock lk(mu_);
    auto it = sessions_.find(std::string(term_id));
    if (it == sessions_.end()) {
      return Error::make(ErrorDomain::Tool, "TERMINAL_NOT_FOUND", "Unknown terminal id: " + std::string(term_id));
    }
    sess = it->second;
  }

  std::stop_callback stop_cb(stop, [&sess]() {
    {
      std::scoped_lock slk(sess->io_mu);
    }
    sess->cv.notify_all();
  });
  std::unique_lock lk(sess->io_mu);
  if (wait_ms > 0 && sess->currentEndOffsetLocked() <= io_cursor && sess->alive.load(std::memory_order_acquire)) {
    sess->cv.wait_for(lk, std::chrono::milliseconds(std::min<int64_t>(wait_ms, 60'000)), [&]() {
      return stop.stop_requested() || !sess->alive.load(std::memory_order_acquire) ||
             sess->currentEndOffsetLocked() > io_cursor;
    });
  }

  PersistentShellReadResult out;
  out.output = sess->sliceFromLocked(io_cursor);
  io_cursor = sess->currentEndOffsetLocked();
  out.cursor = io_cursor;
  out.alive = sess->alive.load(std::memory_order_acquire);
  out.exit_code = sess->exit_code;
  return out;
}

Result<void> PersistentShellManager::sendSignal(std::string_view term_id, std::string_view signal_name) {
  std::shared_ptr<ImplSession> sess;
  {
    std::scoped_lock lk(mu_);
    auto it = sessions_.find(std::string(term_id));
    if (it == sessions_.end()) {
      return Error::make(ErrorDomain::Tool, "TERMINAL_NOT_FOUND", "Unknown terminal id: " + std::string(term_id));
    }
    sess = it->second;
  }
  if (signal_name == "SIGINT" || signal_name == "INT" || signal_name == "ctrl-c") {
    (void)sess->writeRaw("\x03");
    return Result<void>::success();
  }
  if (signal_name == "EOF" || signal_name == "ctrl-d") {
    (void)sess->writeRaw("\x04");
    return Result<void>::success();
  }
  sess->closeNow();
  return Result<void>::success();
}

ShellControlOwner PersistentShellManager::controlOwner(std::string_view term_id) const {
  std::scoped_lock lk(mu_);
  auto it = sessions_.find(std::string(term_id));
  if (it == sessions_.end()) return ShellControlOwner::Agent;
  return static_cast<ShellControlOwner>(it->second->control_owner.load(std::memory_order_acquire));
}

bool PersistentShellManager::setControlOwner(std::string_view term_id, ShellControlOwner owner) {
  std::scoped_lock lk(mu_);
  auto it = sessions_.find(std::string(term_id));
  if (it == sessions_.end()) return false;
  it->second->control_owner.store(static_cast<uint8_t>(owner), std::memory_order_release);
  return true;
}

Result<void> PersistentShellManager::sendUserInput(std::string_view term_id,
                                                   std::string_view input,
                                                   bool append_newline) {
  (void)setControlOwner(term_id, ShellControlOwner::User);
  return sendInput(term_id, input, append_newline);
}

std::string PersistentShellManager::ownerOf(std::string_view term_id) const {
  std::scoped_lock lk(mu_);
  auto it = sessions_.find(std::string(term_id));
  if (it == sessions_.end() || !it->second) return {};
  return it->second->owner_session_id;
}

bool PersistentShellManager::closeSession(std::string_view term_id) {
  std::shared_ptr<ImplSession> sess;
  {
    std::scoped_lock lk(mu_);
    auto it = sessions_.find(std::string(term_id));
    if (it == sessions_.end()) return false;
    sess = std::move(it->second);
    sessions_.erase(it);
    for (auto dit = default_by_owner_.begin(); dit != default_by_owner_.end();) {
      if (dit->second == term_id) dit = default_by_owner_.erase(dit);
      else ++dit;
    }
  }
  sess->closeNow();
  return true;
}

void PersistentShellManager::closeByOwnerSession(std::string_view owner_session_id) {
  std::vector<std::shared_ptr<ImplSession>> to_close;
  {
    std::scoped_lock lk(mu_);
    default_by_owner_.erase(std::string(owner_session_id));
    for (auto it = sessions_.begin(); it != sessions_.end();) {
      if (it->second->owner_session_id == owner_session_id) {
        to_close.push_back(std::move(it->second));
        it = sessions_.erase(it);
      } else {
        ++it;
      }
    }
  }
  for (auto& s : to_close) s->closeNow();
}

void PersistentShellManager::shutdownAll() {
  std::vector<std::shared_ptr<ImplSession>> all;
  {
    std::scoped_lock lk(mu_);
    default_by_owner_.clear();
    for (auto& [_, s] : sessions_) all.push_back(std::move(s));
    sessions_.clear();
  }
  for (auto& s : all) s->closeNow();
}

std::vector<PersistentShellSnapshot> PersistentShellManager::listSessions(std::string_view owner_session_id) const {
  std::vector<std::shared_ptr<ImplSession>> refs;
  {
    std::scoped_lock lk(mu_);
    refs.reserve(sessions_.size());
    for (const auto& [_, s] : sessions_) {
      if (owner_session_id.empty() || s->owner_session_id == owner_session_id) {
        refs.push_back(s);
      }
    }
  }
  std::vector<PersistentShellSnapshot> out;
  out.reserve(refs.size());
  for (const auto& s : refs) {
    std::scoped_lock lk(s->io_mu);
    const size_t tail_len = std::min<size_t>(s->clean_buffer.size(), 16384);
    out.push_back({
        s->id,
        s->owner_session_id,
        s->cwd,
        s->last_command,
        s->clean_buffer.substr(s->clean_buffer.size() - tail_len),
        s->alive.load(std::memory_order_acquire),
        s->exit_code,
        static_cast<ShellControlOwner>(s->control_owner.load(std::memory_order_acquire)),
    });
  }
  return out;
}

}  // namespace dsh::exec
