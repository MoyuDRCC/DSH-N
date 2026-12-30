#include "exec/ptc/ptc_worker_client.h"

#include "base/crypto.h"
#include "base/utf.h"

#include <atomic>
#include <chrono>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <cerrno>
#include <csignal>
#include <cstring>
#include <fcntl.h>
#include <sys/wait.h>
#include <unistd.h>
#ifdef __linux__
#include <sys/prctl.h>
#endif
#endif

namespace dsh::exec {

namespace {

constexpr int kExitPollMs = 20;

std::string makePrivateTempLeaf() {
  std::string uuid = crypto::randomUuidV4();
  std::string short_id;
  for (char c : uuid) {
    if (c != '-') short_id.push_back(c);
    if (short_id.size() == 12) break;
  }
  return "dsh-ptc-" + short_id;
}

}  // namespace

PtcWorkerClient::~PtcWorkerClient() { dispose(300); }

bool PtcWorkerClient::launch(const PtcWorkerLaunchConfig& cfg, std::string& error) {
  session_id_ = cfg.session_id;
  owner_key_ = cfg.owner_key;
  std::error_code ec;
  const auto base_temp = std::filesystem::temp_directory_path(ec);
  if (ec || base_temp.empty()) {
    error = "PTC worker temp root is unavailable";
    return false;
  }
  for (int attempt = 0; attempt < 4; ++attempt) {
    temp_dir_path_ = base_temp / makePrivateTempLeaf();
    if (std::filesystem::create_directories(temp_dir_path_, ec)) {
      owns_temp_dir_ = true;
      break;
    }
    ec.clear();
  }
  if (!owns_temp_dir_) {
    error = "Failed to create private PTC worker temp directory";
    return false;
  }
  temp_dir_utf8_ = utf::wideToUtf8(temp_dir_path_.wstring());

#ifdef _WIN32
  SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, TRUE};
  HANDLE child_in = nullptr, host_out = nullptr, host_in = nullptr, child_out = nullptr;
  if (!CreatePipe(&child_in, &host_out, &sa, 0) || !CreatePipe(&host_in, &child_out, &sa, 0)) {
    error = "Failed to create PTC IPC pipes";
    closePipeHandle(child_in); closePipeHandle(host_out);
    closePipeHandle(host_in); closePipeHandle(child_out);
    return false;
  }
  // 宿主端不可继承，防止被宿主后续其它子进程继承导致 EOF 延迟或句柄泄露
  SetHandleInformation(host_out, HANDLE_FLAG_INHERIT, 0);
  SetHandleInformation(host_in, HANDLE_FLAG_INHERIT, 0);

  HANDLE inherit_list[2] = {child_in, child_out};
  SIZE_T attr_size = 0;
  InitializeProcThreadAttributeList(nullptr, 1, 0, &attr_size);
  std::vector<uint8_t> attr_buf(attr_size);
  auto* attr = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(attr_buf.data());
  bool attr_ok = InitializeProcThreadAttributeList(attr, 1, 0, &attr_size) != FALSE;
  if (attr_ok) {
    attr_ok = UpdateProcThreadAttribute(attr, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST,
                                        inherit_list, sizeof(inherit_list), nullptr, nullptr) != FALSE;
  }
  if (!attr_ok) {
    error = "Failed to initialize PTC handle-list attributes";
    closePipeHandle(child_in); closePipeHandle(host_out);
    closePipeHandle(host_in); closePipeHandle(child_out);
    return false;
  }

  const std::wstring exe_w = utf::utf8ToWide(cfg.executable_utf8);
  const std::wstring dir_w = temp_dir_path_.wstring();
  std::wstring cmd = L"\"" + exe_w + L"\" --ptc-ipc " +
                     std::to_wstring(reinterpret_cast<uintptr_t>(child_in)) + L" " +
                     std::to_wstring(reinterpret_cast<uintptr_t>(child_out));
  std::wstring env_block = buildCleanWorkerEnvironmentBlock(dir_w);

  STARTUPINFOEXW si{};
  si.StartupInfo.cb = sizeof(si);
  si.lpAttributeList = attr;
  PROCESS_INFORMATION pi{};
  const DWORD flags = CREATE_NO_WINDOW | EXTENDED_STARTUPINFO_PRESENT | CREATE_UNICODE_ENVIRONMENT;
  const BOOL ok = CreateProcessW(exe_w.c_str(), cmd.data(), nullptr, nullptr, TRUE,
                                 flags, env_block.data(), dir_w.c_str(),
                                 &si.StartupInfo, &pi);
  const DWORD launch_error = ok ? ERROR_SUCCESS : GetLastError();
  if (attr) DeleteProcThreadAttributeList(attr);
  // 关闭子端句柄，确保子进程退出后宿主读端立即 EOF
  closePipeHandle(child_in);
  closePipeHandle(child_out);
  if (!ok) {
    error = "Failed to launch PTC worker process (error " + std::to_string(launch_error) + ")";
    closePipeHandle(host_in);
    closePipeHandle(host_out);
    return false;
  }
  process_handle_ = pi.hProcess;
  if (pi.hThread) CloseHandle(pi.hThread);

  // Job 对象：宿主句柄全部关闭（含宿主崩溃）时 OS 自动杀掉 worker；限制单进程提交内存并禁用 WER 挂起弹窗
  HANDLE job = CreateJobObjectW(nullptr, nullptr);
  if (job) {
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION info{};
    info.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE |
                                           JOB_OBJECT_LIMIT_PROCESS_MEMORY |
                                           JOB_OBJECT_LIMIT_DIE_ON_UNHANDLED_EXCEPTION;
    info.ProcessMemoryLimit = static_cast<SIZE_T>(cfg.job_memory_limit_bytes);
    if (SetInformationJobObject(job, JobObjectExtendedLimitInformation, &info, sizeof(info)) &&
        AssignProcessToJobObject(job, pi.hProcess)) {
      job_handle_ = job;
    } else {
      CloseHandle(job);
    }
  }

  pipe_ = std::make_unique<FramedPipe>(host_in, host_out, cfg.max_message_bytes);
  reader_thread_ = std::thread([this]() { readerMain(); });
#else
  int p1[2] = {-1, -1}, p2[2] = {-1, -1};
  if (pipe(p1) != 0 || pipe(p2) != 0) {
    error = "Failed to create PTC IPC pipes";
    for (int fd : {p1[0], p1[1], p2[0], p2[1]}) if (fd >= 0) closePipeHandle(fd);
    return false;
  }
  // fork 前预分配参数字符串与环境向量，确保多线程宿主 fork 后子进程仅调用 async-signal-safe 接口
  std::string rd_str = std::to_string(p1[0]);
  std::string wr_str = std::to_string(p2[1]);
  std::string exe_path = cfg.executable_utf8;
  std::string flag_arg = "--ptc-ipc";
  auto env_vars = buildCleanWorkerEnvironmentVars(temp_dir_utf8_);
  std::vector<char*> envp;
  for (auto& v : env_vars) envp.push_back(v.data());
  envp.push_back(nullptr);
  char* const argv[] = {exe_path.data(), flag_arg.data(), rd_str.data(), wr_str.data(), nullptr};
  const std::string child_cwd = temp_dir_path_.string();
  const pid_t pid = fork();
  if (pid < 0) {
    error = "Failed to fork PTC worker";
    for (int fd : {p1[0], p1[1], p2[0], p2[1]}) closePipeHandle(fd);
    return false;
  }
  if (pid == 0) {
    // 子进程：新会话与进程组（宿主退出/崩溃时进程组可被整体终止），无动态内存分配
    setsid();
#ifdef __linux__
    prctl(PR_SET_PDEATHSIG, SIGKILL);
#endif
    closePipeHandle(p1[1]);
    closePipeHandle(p2[0]);
    fcntl(p1[0], F_SETFD, 0);
    fcntl(p2[1], F_SETFD, 0);
    (void)chdir(child_cwd.c_str());
    execve(exe_path.c_str(), argv, envp.data());
    _exit(127);
  }
  pid_ = pid;
  closePipeHandle(p1[0]);
  closePipeHandle(p2[1]);
  pipe_ = std::make_unique<FramedPipe>(p2[0], p1[1], cfg.max_message_bytes);
  reader_thread_ = std::thread([this]() { readerMain(); });
#endif

  // 发送 init 握手（不依赖后台线程响应，直接同步等待首帧，失败快速回收）
  const auto init_msg = ptcwire::makeInitMessage(cfg.session_id, cfg.owner_key, cfg.ephemeral,
                                                 temp_dir_utf8_, cfg.memory_limit_bytes,
                                                 cfg.max_message_bytes);
  std::string send_err;
  if (!send(init_msg, &send_err)) {
    error = "Failed to send worker init: " + send_err;
    dispose(0);
    return false;
  }
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
  while (std::chrono::steady_clock::now() < deadline) {
    auto m = popMessage(std::chrono::milliseconds(200));
    if (!m.has_value()) {
      if (readerClosed() || !isProcessAlive()) break;
      continue;
    }
    if (ptcwire::strOr(*m, "type") == "initAck") {
      if (ptcwire::boolOr(*m, "ok")) return true;
      error = "Worker rejected init: " + ptcwire::strOr(*m, "error");
      dispose(0);
      return false;
    }
    error = "Unexpected frame before worker initAck";
    dispose(0);
    return false;
  }
  error = "PTC worker initAck timed out";
  dispose(0);
  return false;
}

bool PtcWorkerClient::send(const nlohmann::json& msg, std::string* error) {
  if (!pipe_) return false;
  return pipe_->writeMessage(msg, error);
}

std::optional<nlohmann::json> PtcWorkerClient::popMessage(std::chrono::milliseconds max_wait) {
  std::unique_lock lk(q_mu_);
  if (queue_.empty()) {
    q_cv_.wait_for(lk, max_wait, [this]() { return !queue_.empty() || eof_; });
  }
  if (queue_.empty()) return std::nullopt;
  auto item = std::move(queue_.front());
  queue_.pop_front();
  return item;
}

bool PtcWorkerClient::readerClosed() const noexcept {
  std::scoped_lock lk(q_mu_);
  return eof_;
}

void PtcWorkerClient::readerMain() {
  for (;;) {
    nlohmann::json msg;
    const auto res = pipe_->readMessage(msg);
    if (res != FramedPipe::ReadResult::Ok) break;
    {
      std::scoped_lock lk(q_mu_);
      queue_.push_back(std::move(msg));
    }
    q_cv_.notify_all();
  }
  {
    std::scoped_lock lk(q_mu_);
    eof_ = true;
  }
  q_cv_.notify_all();
}

bool PtcWorkerClient::isProcessAlive() {
  std::scoped_lock lk(proc_mu_);
#ifdef _WIN32
  if (!process_handle_) return false;
  return WaitForSingleObject(static_cast<HANDLE>(process_handle_), 0) == WAIT_TIMEOUT;
#else
  if (pid_ <= 0 || reaped_) return false;
  int st = 0;
  const pid_t r = waitpid(pid_, &st, WNOHANG);
  if (r == pid_) {
    reaped_ = true;
    exit_code_ = WIFEXITED(st) ? WEXITSTATUS(st) : -1;
    return false;
  }
  return true;
#endif
}

void PtcWorkerClient::terminate() {
  std::scoped_lock lk(proc_mu_);
#ifdef _WIN32
  if (job_handle_) TerminateJobObject(static_cast<HANDLE>(job_handle_), 1);
  if (process_handle_) TerminateProcess(static_cast<HANDLE>(process_handle_), 1);
#else
  if (pid_ > 0 && !reaped_) {
    kill(-pid_, SIGKILL);
    kill(pid_, SIGKILL);
  }
#endif
}

void PtcWorkerClient::dispose(int grace_ms) {
  std::scoped_lock dispose_lk(dispose_mu_);
  if (cleaned_) return;
  if (pipe_ && isProcessAlive()) {
    (void)send(ptcwire::makeShutdownMessage());
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(grace_ms);
    while (isProcessAlive() && std::chrono::steady_clock::now() < deadline) {
      std::this_thread::sleep_for(std::chrono::milliseconds(kExitPollMs));
    }
  }
  if (isProcessAlive()) terminate();
  waitReaped();
  // 子进程退出后关闭其所有管道写端引用，读线程收到 EOF 自动退出
  if (pipe_) pipe_->closeWrite();
  if (reader_thread_.joinable()) reader_thread_.join();
  pipe_.reset();

#ifdef _WIN32
  {
    std::scoped_lock lk(proc_mu_);
    if (job_handle_) { CloseHandle(static_cast<HANDLE>(job_handle_)); job_handle_ = nullptr; }
    if (process_handle_) { CloseHandle(static_cast<HANDLE>(process_handle_)); process_handle_ = nullptr; }
  }
#endif

  if (owns_temp_dir_ && !temp_dir_path_.empty()) {
    std::error_code ec;
    std::filesystem::remove_all(temp_dir_path_, ec);
    owns_temp_dir_ = false;
  }
  cleaned_ = true;
}

void PtcWorkerClient::waitReaped() noexcept {
#ifdef _WIN32
  HANDLE h = nullptr;
  {
    std::scoped_lock lk(proc_mu_);
    h = static_cast<HANDLE>(process_handle_);
  }
  if (h) WaitForSingleObject(h, 10000);
#else
  for (int i = 0; i < 200; ++i) {
    {
      std::scoped_lock lk(proc_mu_);
      if (reaped_) return;
    }
    if (!isProcessAlive()) return;
    std::this_thread::sleep_for(std::chrono::milliseconds(kExitPollMs));
  }
  terminate();
  {
    std::scoped_lock lk(proc_mu_);
    if (!reaped_ && pid_ > 0) {
      int st = 0;
      while (waitpid(pid_, &st, 0) < 0 && errno == EINTR) {}
      reaped_ = true;
    }
  }
#endif
}

}  // namespace dsh::exec
