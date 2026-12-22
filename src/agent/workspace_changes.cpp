#include "agent/workspace_changes.h"

#include "base/utf.h"
#include "exec/runtime/child_environment.h"

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <sstream>
#include <thread>
#include <vector>

#if defined(_WIN32)
#  ifndef NOMINMAX
#    define NOMINMAX
#  endif
#  include <windows.h>
#else
#  include <fcntl.h>
#  include <signal.h>
#  include <sys/wait.h>
#  include <unistd.h>
#endif

namespace dsh::agent {

namespace {

struct QuickGitResult {
  bool ok = false;
  std::string stdout_text;
};

// 执行单条只读 git 子进程，严格施加硬超时（默认 3000ms），超时立即杀进程放弃
QuickGitResult runQuickGit(const std::string& cwd_utf8,
                           const std::vector<std::string>& args,
                           int64_t timeout_ms,
                           std::stop_token stop) {
  QuickGitResult res;
  if (cwd_utf8.empty() || cwd_utf8.starts_with("ssh://") || stop.stop_requested()) return res;

#if defined(_WIN32)
  std::wstring cmdline = L"git";
  for (const auto& a : args) {
    cmdline.push_back(L' ');
    const std::wstring wa = utf::utf8ToWide(a);
    if (wa.find(L' ') != std::wstring::npos || wa.find(L'"') != std::wstring::npos) {
      cmdline.push_back(L'"');
      cmdline.append(wa);
      cmdline.push_back(L'"');
    } else {
      cmdline.append(wa);
    }
  }

  SECURITY_ATTRIBUTES sa{sizeof(SECURITY_ATTRIBUTES), nullptr, TRUE};
  HANDLE out_rd = nullptr, out_wr = nullptr;
  if (!CreatePipe(&out_rd, &out_wr, &sa, 0)) return res;
  SetHandleInformation(out_rd, HANDLE_FLAG_INHERIT, 0);

  STARTUPINFOW si{};
  si.cb = sizeof(si);
  si.dwFlags = STARTF_USESTDHANDLES | STARTF_USESHOWWINDOW;
  si.wShowWindow = SW_HIDE;
  si.hStdOutput = out_wr;
  si.hStdError = out_wr;

  HANDLE job = CreateJobObjectW(nullptr, nullptr);
  if (job != nullptr) {
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION jeli{};
    jeli.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    SetInformationJobObject(job, JobObjectExtendedLimitInformation, &jeli, sizeof(jeli));
  }

  PROCESS_INFORMATION pi{};
  const std::wstring w_cwd = utf::utf8ToWide(cwd_utf8);
  // 统一 ChildEnvironment：内部 git 子进程同样不继承宿主敏感变量。
  std::vector<wchar_t> env_block = exec::buildChildEnvironmentBlock({});
  const DWORD flags = CREATE_NO_WINDOW | CREATE_UNICODE_ENVIRONMENT | (job != nullptr ? CREATE_SUSPENDED : 0u);
  const BOOL ok = CreateProcessW(nullptr, cmdline.data(), nullptr, nullptr, TRUE,
                                 flags, env_block.data(), w_cwd.c_str(), &si, &pi);
  CloseHandle(out_wr);
  if (!ok) {
    if (job != nullptr) CloseHandle(job);
    CloseHandle(out_rd);
    return res;
  }
  if (job != nullptr) {
    AssignProcessToJobObject(job, pi.hProcess);
    ResumeThread(pi.hThread);
  }

  std::string buf;
  buf.reserve(4096);
  std::thread reader([&]() {
    char tmp[4096];
    DWORD n = 0;
    while (ReadFile(out_rd, tmp, sizeof(tmp), &n, nullptr) && n > 0) {
      if (buf.size() < 512u * 1024u) {
        buf.append(tmp, std::min<size_t>(n, 512u * 1024u - buf.size()));
      }
    }
  });

  const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(std::max<int64_t>(200, timeout_ms));
  bool timed_out = false;
  while (true) {
    if (stop.stop_requested() || std::chrono::steady_clock::now() >= deadline) {
      timed_out = true;
      // 终止整个 Job 进程树，避免孙进程持有管道写端导致 reader 线程阻塞
      if (job != nullptr) TerminateJobObject(job, 1);
      else TerminateProcess(pi.hProcess, 1);
      break;
    }
    const DWORD wr = WaitForSingleObject(pi.hProcess, 30);
    if (wr == WAIT_OBJECT_0) break;
  }

  DWORD exit_code = 1;
  if (!timed_out) {
    GetExitCodeProcess(pi.hProcess, &exit_code);
  }
  if (job != nullptr) CloseHandle(job);
  CloseHandle(pi.hProcess);
  CloseHandle(pi.hThread);
  if (reader.joinable()) reader.join();
  CloseHandle(out_rd);

  if (!timed_out && exit_code == 0) {
    res.ok = true;
    res.stdout_text = std::move(buf);
  }
  return res;
#else
  int pipefd[2]{-1, -1};
  if (::pipe(pipefd) != 0) return res;
  // 统一 ChildEnvironment：fork 前算好净化后的环境集合。
  const exec::ChildEnvEntries sanitized_env = exec::buildChildEnvironment({});
  // fork 后子进程只做 async-signal-safe 的事：环境在 fork 前拼成 NAME=VALUE 与 envp。
  std::vector<std::string> env_storage;
  env_storage.reserve(sanitized_env.size());
  for (const auto& [k, v] : sanitized_env) env_storage.push_back(k + "=" + v);
  std::vector<char*> envp;
  envp.reserve(env_storage.size() + 1);
  for (auto& s : env_storage) envp.push_back(s.data());
  envp.push_back(nullptr);
  const pid_t pid = ::fork();
  if (pid < 0) {
    ::close(pipefd[0]);
    ::close(pipefd[1]);
    return res;
  }
  if (pid == 0) {
    // 不再 unsetenv/setenv（多线程 fork 后可能死锁）：直接换 environ 指针后 exec
    ::environ = envp.data();
    ::close(pipefd[0]);
    ::dup2(pipefd[1], STDOUT_FILENO);
    ::dup2(pipefd[1], STDERR_FILENO);
    ::close(pipefd[1]);
    if (::chdir(cwd_utf8.c_str()) != 0) _exit(126);
    std::vector<char*> argv;
    std::string bin = "git";
    argv.push_back(bin.data());
    std::vector<std::string> copy = args;
    for (auto& s : copy) argv.push_back(s.data());
    argv.push_back(nullptr);
    ::execvp("git", argv.data());
    _exit(127);
  }
  ::close(pipefd[1]);
  ::fcntl(pipefd[0], F_SETFL, O_NONBLOCK);
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(std::max<int64_t>(200, timeout_ms));
  std::string buf;
  int status = 0;
  bool exited = false;
  bool timed_out = false;
  char tmp[4096];
  while (!exited) {
    ssize_t n = 0;
    while ((n = ::read(pipefd[0], tmp, sizeof(tmp))) > 0) {
      if (buf.size() < 512u * 1024u) buf.append(tmp, static_cast<size_t>(n));
    }
    const pid_t w = ::waitpid(pid, &status, WNOHANG);
    if (w == pid) {
      exited = true;
      break;
    }
    if (stop.stop_requested() || std::chrono::steady_clock::now() >= deadline) {
      timed_out = true;
      ::kill(pid, SIGKILL);
      ::waitpid(pid, &status, 0);
      break;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
  }
  while (true) {
    const ssize_t n = ::read(pipefd[0], tmp, sizeof(tmp));
    if (n <= 0) break;
    if (buf.size() < 512u * 1024u) buf.append(tmp, static_cast<size_t>(n));
  }
  ::close(pipefd[0]);
  if (!timed_out && exited && WIFEXITED(status) && WEXITSTATUS(status) == 0) {
    res.ok = true;
    res.stdout_text = std::move(buf);
  }
  return res;
#endif
}

bool isGitWorkspace(const std::string& ws_utf8) {
  if (ws_utf8.empty() || ws_utf8.starts_with("ssh://")) return false;
  std::error_code ec;
  std::filesystem::path cur(utf::utf8ToWide(ws_utf8));
  for (int i = 0; i < 8 && !cur.empty(); ++i) {
    if (std::filesystem::exists(cur / ".git", ec)) return true;
    auto parent = cur.parent_path();
    if (parent == cur) break;
    cur = std::move(parent);
  }
  return false;
}

}  // namespace

TurnWorkspaceChangesTracker::TurnWorkspaceChangesTracker(std::string workspace_root, int64_t timeout_ms)
    : workspace_root_(std::move(workspace_root)), timeout_ms_(timeout_ms) {}

bool TurnWorkspaceChangesTracker::captureSnapshot(std::unordered_map<std::string, FileSnap>& out,
                                                  std::stop_token stop) const {
  out.clear();
  if (!isGitWorkspace(workspace_root_)) return false;

  // 禁用 quotepath 防止中文/UTF-8 路径被转义为八进制
  const auto st = runQuickGit(
      workspace_root_, {"-c", "core.quotepath=false", "status", "--porcelain=v1", "-uall"}, timeout_ms_, stop);
  if (!st.ok) return false;

  std::istringstream iss(st.stdout_text);
  std::string line;
  while (std::getline(iss, line)) {
    if (!line.empty() && line.back() == '\r') line.pop_back();
    if (line.size() < 4) continue;
    const std::string xy = line.substr(0, 2);
    std::string path = line.substr(3);
    if (const size_t arrow = path.find(" -> "); arrow != std::string::npos) {
      path = path.substr(arrow + 4);
    }
    if (path.size() >= 2 && path.front() == '"' && path.back() == '"') {
      path = path.substr(1, path.size() - 2);
    }
    if (!path.empty()) {
      out[path].status = xy;
    }
  }

  // 合并工作区与暂存区行级增删统计；新仓库尚无 HEAD 提交时自动降级为工作区+暂存区合并统计
  auto parseNumstat = [&](const std::string& text, bool accumulate) {
    std::istringstream nss(text);
    while (std::getline(nss, line)) {
      if (!line.empty() && line.back() == '\r') line.pop_back();
      const size_t t1 = line.find('\t');
      if (t1 == std::string::npos) continue;
      const size_t t2 = line.find('\t', t1 + 1);
      if (t2 == std::string::npos) continue;
      const std::string a_str = line.substr(0, t1);
      const std::string d_str = line.substr(t1 + 1, t2 - t1 - 1);
      const std::string path = line.substr(t2 + 1);
      if (path.empty()) continue;
      auto& f = out[path];
      const int add_v = (a_str != "-") ? std::max(0, std::atoi(a_str.c_str())) : 0;
      const int rem_v = (d_str != "-") ? std::max(0, std::atoi(d_str.c_str())) : 0;
      if (accumulate) {
        f.added += add_v;
        f.removed += rem_v;
      } else {
        f.added = add_v;
        f.removed = rem_v;
      }
    }
  };

  const auto ns_head = runQuickGit(
      workspace_root_, {"-c", "core.quotepath=false", "diff", "--numstat", "HEAD"}, timeout_ms_, stop);
  if (ns_head.ok) {
    parseNumstat(ns_head.stdout_text, false);
  } else {
    const auto ns_wt = runQuickGit(
        workspace_root_, {"-c", "core.quotepath=false", "diff", "--numstat"}, timeout_ms_, stop);
    if (ns_wt.ok) parseNumstat(ns_wt.stdout_text, true);
    const auto ns_idx = runQuickGit(
        workspace_root_, {"-c", "core.quotepath=false", "diff", "--cached", "--numstat"}, timeout_ms_, stop);
    if (ns_idx.ok) parseNumstat(ns_idx.stdout_text, true);
  }
  return true;
}

void TurnWorkspaceChangesTracker::captureBaseline(std::stop_token stop) {
  baseline_ok_ = captureSnapshot(baseline_, stop);
}

std::optional<compat::SessionEvent> TurnWorkspaceChangesTracker::buildTurnChangesEvent(
    int turn,
    int64_t now_ms,
    std::stop_token stop) const {
  if (!baseline_ok_) return std::nullopt;
  std::unordered_map<std::string, FileSnap> after;
  if (!captureSnapshot(after, stop)) return std::nullopt;

  nlohmann::json changes = nlohmann::json::array();
  for (const auto& [path, cur] : after) {
    const auto bit = baseline_.find(path);
    const bool changed = (bit == baseline_.end()) ||
                         (bit->second.status != cur.status) ||
                         (bit->second.added != cur.added) ||
                         (bit->second.removed != cur.removed);
    if (!changed) continue;
    std::string kind = "modified";
    if (cur.status == "??" || cur.status.find('A') != std::string::npos) kind = "added";
    else if (cur.status.find('D') != std::string::npos) kind = "deleted";
    const int d_add = (bit == baseline_.end()) ? cur.added : std::max(0, cur.added - bit->second.added);
    const int d_rem = (bit == baseline_.end()) ? cur.removed : std::max(0, cur.removed - bit->second.removed);
    changes.push_back({
        {"path", path},
        {"kind", kind},
        {"added", d_add > 0 ? d_add : cur.added},
        {"removed", d_rem > 0 ? d_rem : cur.removed},
    });
  }
  if (changes.empty()) return std::nullopt;

  return compat::SessionEvent{
      "workspace/changes",
      0,
      now_ms,
      {{"turn", turn}, {"changes", std::move(changes)}},
  };
}

}  // namespace dsh::agent
