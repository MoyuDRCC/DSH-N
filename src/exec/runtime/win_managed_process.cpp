#include "exec/runtime/win_managed_process.h"

#include "base/crypto.h"
#include "base/utf.h"
#include "exec/runtime/child_environment.h"
#include "exec/runtime/sandbox_runner.h"
#include "exec/runtime/shell_probe.h"

#include <tlhelp32.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <queue>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace dsh::exec {

namespace {

inline constexpr DWORD kPipeBufferBytes = 65536;
inline constexpr int kMaxSyncReadsPerTurn = 8;
inline constexpr int64_t kPipeDrainIdleMs = 250;
inline constexpr int64_t kPipeDrainHardMaxMs = 3000;
inline constexpr int64_t kTerminateDrainMs = 150;
inline constexpr int64_t kDestroyProcWaitMs = 2000;
inline constexpr int64_t kStandbyIdleTtlSec = 60;
inline constexpr size_t kStandbyMaxPayloadBytes = 60u * 1024u;

uint64_t fileTimeToU64(const FILETIME& ft) noexcept {
  return (static_cast<uint64_t>(ft.dwHighDateTime) << 32) | static_cast<uint64_t>(ft.dwLowDateTime);
}

// 遍历 PID 父子链终结所有逃逸出 Job Object 的子孙进程（如 Store 版 MSIX pwsh 派生的常规子进程）
void terminateDescendantTree(DWORD root_pid, uint64_t root_creation_time) {
  if (root_pid == 0) return;
  HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
  if (snap == INVALID_HANDLE_VALUE) return;

  std::unordered_map<DWORD, std::vector<DWORD>> children;
  PROCESSENTRY32W pe{};
  pe.dwSize = sizeof(pe);
  if (Process32FirstW(snap, &pe)) {
    do {
      if (pe.th32ProcessID != 0 && pe.th32ProcessID != pe.th32ParentProcessID) {
        children[pe.th32ParentProcessID].push_back(pe.th32ProcessID);
      }
    } while (Process32NextW(snap, &pe));
  }
  CloseHandle(snap);

  std::vector<DWORD> descendants;
  std::unordered_set<DWORD> visited{root_pid};
  std::queue<DWORD> q;
  q.push(root_pid);
  while (!q.empty()) {
    const DWORD cur = q.front();
    q.pop();
    auto it = children.find(cur);
    if (it == children.end()) continue;
    for (DWORD child : it->second) {
      if (visited.insert(child).second) {
        descendants.push_back(child);
        q.push(child);
      }
    }
  }

  // 自叶向根终止，并通过创建时间校验防止 PID 复用误杀无关进程
  for (auto it = descendants.rbegin(); it != descendants.rend(); ++it) {
    HANDLE hp = OpenProcess(PROCESS_TERMINATE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, *it);
    if (hp == nullptr) continue;
    const uint64_t ct = queryWinProcessCreationTime(hp);
    if (root_creation_time == 0 || ct == 0 || ct >= root_creation_time) {
      TerminateProcess(hp, 1);
    }
    CloseHandle(hp);
  }
}

struct OverlappedPipeReader {
  HANDLE pipe = nullptr;
  HANDLE ev = nullptr;
  OVERLAPPED ov{};
  std::vector<char> buf;
  bool pending = false;
  bool closed = false;
  agent::RingStreamBuffer* target = nullptr;

  void init(HANDLE h_pipe, agent::RingStreamBuffer* out_buf) {
    pipe = h_pipe;
    target = out_buf;
    buf.resize(kPipeBufferBytes);
    ev = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    closed = (pipe == nullptr || ev == nullptr);
  }

  // 单轮限流读取，避免高频刷屏进程同步占满循环饿死唤醒事件与超时检测
  bool pump(bool& out_received_data) {
    for (int i = 0; i < kMaxSyncReadsPerTurn && !closed && !pending; ++i) {
      ZeroMemory(&ov, sizeof(ov));
      ov.hEvent = ev;
      ResetEvent(ev);
      DWORD n = 0;
      if (ReadFile(pipe, buf.data(), static_cast<DWORD>(buf.size()), &n, &ov)) {
        if (n > 0) {
          target->append(std::string_view(buf.data(), static_cast<size_t>(n)));
          out_received_data = true;
        }
      } else if (GetLastError() == ERROR_IO_PENDING) {
        pending = true;
      } else {
        closed = true;
      }
    }
    return !closed && !pending;
  }

  void completeSignaled(bool& out_received_data) {
    if (!pending) return;
    pending = false;
    DWORD n = 0;
    if (GetOverlappedResult(pipe, &ov, &n, FALSE)) {
      if (n > 0) {
        target->append(std::string_view(buf.data(), static_cast<size_t>(n)));
        out_received_data = true;
      }
    } else {
      closed = true;
    }
  }

  // 取消在途异步读并等待内核彻底解绑 OVERLAPPED，避免对象销毁后内核写越界
  void cancelAndClose() {
    if (pipe != nullptr) {
      if (pending) {
        CancelIoEx(pipe, &ov);
        DWORD n = 0;
        if (GetOverlappedResult(pipe, &ov, &n, TRUE) && n > 0) {
          target->append(std::string_view(buf.data(), static_cast<size_t>(n)));
        }
        pending = false;
      }
      CloseHandle(pipe);
      pipe = nullptr;
    }
    closed = true;
    if (ev != nullptr) {
      CloseHandle(ev);
      ev = nullptr;
    }
  }
};

class WinManagedProcess final : public agent::ManagedProcess {
public:
  WinManagedProcess(HANDLE job,
                    HANDLE process,
                    DWORD root_pid,
                    uint64_t root_creation_time,
                    HANDLE out_rd,
                    HANDLE err_rd,
                    std::optional<std::filesystem::path> temp_script,
                    std::function<void()> on_destroy,
                    size_t ring_cap)
      : agent::ManagedProcess(std::max<size_t>(ring_cap, 512u * 1024u)),
        job_(job),
        process_(process),
        root_pid_(root_pid),
        root_creation_time_(root_creation_time),
        temp_script_(std::move(temp_script)),
        on_destroy_(std::move(on_destroy)) {
    wake_ev_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    out_reader_.init(out_rd, &stdout_buf_);
    err_reader_.init(err_rd, &stderr_buf_);
    monitor_thread_ = std::thread([this]() { monitorLifecycle(); });
  }

  ~WinManagedProcess() override {
    destroying_.store(true, std::memory_order_release);
    // 仅在进程尚未自然退出时才执行进程树清理，避免正常结束的每次命令白跑全局进程快照
    if (isRunning()) {
      terminateTree();
    }
    if (wake_ev_ != nullptr) SetEvent(wake_ev_);
    if (monitor_thread_.joinable()) {
      if (monitor_thread_.get_id() == std::this_thread::get_id()) {
        monitor_thread_.detach();
      } else {
        monitor_thread_.join();
      }
    }
    out_reader_.cancelAndClose();
    err_reader_.cancelAndClose();
    if (wake_ev_ != nullptr) CloseHandle(wake_ev_);
    if (process_ != nullptr) CloseHandle(process_);
    if (job_ != nullptr) CloseHandle(job_);
    if (on_destroy_) on_destroy_();
  }

  bool isRunning() const override {
    std::scoped_lock lk(exit_mu_);
    return !exited_;
  }

  bool waitForExit(int64_t timeout_ms, std::stop_token stop) override {
    std::stop_callback stop_cb(stop, [this]() {
      {
        std::scoped_lock lk(exit_mu_);
      }
      exit_cv_.notify_all();
    });
    const auto deadline = std::chrono::steady_clock::now() +
                          std::chrono::milliseconds(std::max<int64_t>(timeout_ms, 10));
    std::unique_lock lk(exit_mu_);
    exit_cv_.wait_until(lk, deadline, [this, &stop]() {
      return exited_ || stop.stop_requested();
    });
    return exited_;
  }

  void terminateTree() override {
    if (!isRunning()) return;
    if (!terminated_.exchange(true, std::memory_order_acq_rel)) {
      // 先沿 PID 父子树清理 MSIX 逃逸子进程，再由 Job Object 与直接句柄兜底终止
      terminateDescendantTree(root_pid_, root_creation_time_);
      if (job_ != nullptr) {
        TerminateJobObject(job_, 1);
      }
      if (process_ != nullptr) {
        TerminateProcess(process_, 1);
      }
      if (wake_ev_ != nullptr) {
        SetEvent(wake_ev_);
      }
    }
  }

  int exitCode() const override {
    std::scoped_lock lk(exit_mu_);
    return exit_code_;
  }

private:
  // 单线程事件泵：同时监听进程退出、双路异步管道与主动唤醒事件，并对孤儿管道实施有界排空
  void monitorLifecycle() {
    using Clock = std::chrono::steady_clock;
    bool proc_exited = false;
    DWORD raw_code = 1;
    Clock::time_point hard_deadline{};
    Clock::time_point idle_deadline{};
    std::optional<Clock::time_point> destroy_proc_deadline;

    auto armDrainDeadlines = [&](Clock::time_point now) {
      if (terminated_.load(std::memory_order_acquire)) {
        hard_deadline = now + std::chrono::milliseconds(kTerminateDrainMs);
        idle_deadline = hard_deadline;
      } else {
        hard_deadline = now + std::chrono::milliseconds(kPipeDrainHardMaxMs);
        idle_deadline = now + std::chrono::milliseconds(kPipeDrainIdleMs);
      }
    };

    bool data_got = false;
    const bool out_init_more = out_reader_.pump(data_got);
    const bool err_init_more = err_reader_.pump(data_got);
    bool burst_more = out_init_more || err_init_more;

    while (true) {
      const auto now = Clock::now();
      if (proc_exited) {
        if ((out_reader_.closed && err_reader_.closed) ||
            destroying_.load(std::memory_order_acquire) ||
            now >= hard_deadline || now >= idle_deadline) {
          break;
        }
      } else if (destroying_.load(std::memory_order_acquire)) {
        if (!destroy_proc_deadline.has_value()) {
          destroy_proc_deadline = now + std::chrono::milliseconds(kDestroyProcWaitMs);
        } else if (now >= *destroy_proc_deadline) {
          break;
        }
      }

      DWORD wait_ms = INFINITE;
      if (burst_more) {
        wait_ms = 0;
      } else if (proc_exited) {
        const auto target = std::min(hard_deadline, idle_deadline);
        const auto rem = std::chrono::duration_cast<std::chrono::milliseconds>(target - now).count();
        wait_ms = rem > 0 ? static_cast<DWORD>(rem) : 0;
      } else if (destroy_proc_deadline.has_value()) {
        const auto rem =
            std::chrono::duration_cast<std::chrono::milliseconds>(*destroy_proc_deadline - now).count();
        wait_ms = rem > 0 ? static_cast<DWORD>(rem) : 0;
      }

      HANDLE handles[4]{};
      DWORD count = 0;
      DWORD idx_wake = DWORD(-1);
      DWORD idx_out = DWORD(-1);
      DWORD idx_err = DWORD(-1);
      DWORD idx_proc = DWORD(-1);
      if (wake_ev_ != nullptr) { idx_wake = count; handles[count++] = wake_ev_; }
      if (out_reader_.pending) { idx_out = count; handles[count++] = out_reader_.ev; }
      if (err_reader_.pending) { idx_err = count; handles[count++] = err_reader_.ev; }
      if (!proc_exited && process_ != nullptr) { idx_proc = count; handles[count++] = process_; }
      if (count == 0) break;

      const DWORD wr = WaitForMultipleObjects(count, handles, FALSE, wait_ms);
      data_got = false;
      burst_more = false;

      if (wr >= WAIT_OBJECT_0 && wr < WAIT_OBJECT_0 + count) {
        const DWORD fired = wr - WAIT_OBJECT_0;
        if (fired == idx_wake) {
          ResetEvent(wake_ev_);
          if (proc_exited && terminated_.load(std::memory_order_acquire)) {
            const auto cap = Clock::now() + std::chrono::milliseconds(kTerminateDrainMs);
            hard_deadline = std::min(hard_deadline, cap);
            idle_deadline = std::min(idle_deadline, cap);
          }
        } else if (fired == idx_out) {
          out_reader_.completeSignaled(data_got);
        } else if (fired == idx_err) {
          err_reader_.completeSignaled(data_got);
        } else if (fired == idx_proc) {
          GetExitCodeProcess(process_, &raw_code);
          proc_exited = true;
          if (job_ != nullptr) TerminateJobObject(job_, 1);
          armDrainDeadlines(Clock::now());
        }
      } else if (wr != WAIT_TIMEOUT) {
        break;
      }

      if (!out_reader_.closed && !out_reader_.pending && out_reader_.pump(data_got)) burst_more = true;
      if (!err_reader_.closed && !err_reader_.pending && err_reader_.pump(data_got)) burst_more = true;

      if (proc_exited && data_got) {
        idle_deadline = std::min(hard_deadline, Clock::now() + std::chrono::milliseconds(kPipeDrainIdleMs));
      }
    }

    out_reader_.cancelAndClose();
    err_reader_.cancelAndClose();

    if (temp_script_.has_value()) {
      std::error_code ec;
      std::filesystem::remove(*temp_script_, ec);
    }

    notifyExited(static_cast<int>(raw_code));
  }

  HANDLE job_ = nullptr;
  HANDLE process_ = nullptr;
  DWORD root_pid_ = 0;
  uint64_t root_creation_time_ = 0;
  HANDLE wake_ev_ = nullptr;
  OverlappedPipeReader out_reader_;
  OverlappedPipeReader err_reader_;
  std::optional<std::filesystem::path> temp_script_;
  std::function<void()> on_destroy_;
  std::atomic<bool> terminated_{false};
  std::atomic<bool> destroying_{false};
  std::thread monitor_thread_;
};

// 构造一次性待命 pwsh 的引导命令行：空闲期提前完成 CLR、编码、路径模块与脚本编译器预热，命令到来经 stdin 直传零落盘执行
std::wstring buildWarmStandbyCommandLine(const ShellRuntimeInfo& info) {
  static constexpr std::string_view kBootstrap =
      "[Console]::OutputEncoding = [System.Text.UTF8Encoding]::new($false); "
      "$OutputEncoding = [System.Text.UTF8Encoding]::new($false)\n"
      "$ProgressPreference = 'SilentlyContinue'\n"
      "$null = Get-Location\n"
      "$null = [ScriptBlock]::Create('')\n"
      "$__sr = [System.IO.StreamReader]::new([Console]::OpenStandardInput(), [System.Text.UTF8Encoding]::new($false))\n"
      "$__cwd = $__sr.ReadLine()\n"
      "$__cmd = $__sr.ReadToEnd()\n"
      "$__sr.Dispose()\n"
      "if ($null -eq $__cwd) { exit 0 }\n"
      "Set-Location -LiteralPath $__cwd\n"
      "[System.IO.Directory]::SetCurrentDirectory((Get-Location -PSProvider FileSystem).ProviderPath)\n"
      "$global:LASTEXITCODE = 0\n"
      "& ([ScriptBlock]::Create($__cmd + \"`nif (-not `$?) { exit `$(if (`$global:LASTEXITCODE) { `$global:LASTEXITCODE } else { 1 }) }`n\"))\n"
      "exit 0\n";
  const std::wstring script_w = utf::utf8ToWide(kBootstrap);
  const auto* raw_bytes = reinterpret_cast<const uint8_t*>(script_w.data());
  const std::string b64 = crypto::toBase64({raw_bytes, script_w.size() * sizeof(wchar_t)});
  return L"\"" + utf::utf8ToWide(info.executable_path) +
         L"\" -NoLogo -NoProfile -NonInteractive -ExecutionPolicy Bypass -EncodedCommand " +
         utf::utf8ToWide(b64);
}

struct WarmStandbySlot {
  HANDLE job = nullptr;
  HANDLE process = nullptr;
  DWORD pid = 0;
  uint64_t creation_time = 0;
  HANDLE in_wr = nullptr;
  HANDLE out_rd = nullptr;
  HANDLE err_rd = nullptr;
  std::chrono::steady_clock::time_point created_at{};

  bool valid() const noexcept { return process != nullptr && in_wr != nullptr; }
  bool alive() const noexcept {
    return process != nullptr && WaitForSingleObject(process, 0) == WAIT_TIMEOUT;
  }

  WarmStandbySlot take() noexcept {
    WarmStandbySlot s = *this;
    *this = {};
    return s;
  }

  void destroy() noexcept {
    if (in_wr != nullptr) { CloseHandle(in_wr); in_wr = nullptr; }
    if (job != nullptr) { TerminateJobObject(job, 0); CloseHandle(job); job = nullptr; }
    if (process != nullptr) { TerminateProcess(process, 0); CloseHandle(process); process = nullptr; }
    if (out_rd != nullptr) { CloseHandle(out_rd); out_rd = nullptr; }
    if (err_rd != nullptr) { CloseHandle(err_rd); err_rd = nullptr; }
    pid = 0;
    creation_time = 0;
  }
};

WarmStandbySlot spawnWarmStandbySlot(const ShellRuntimeInfo& info) {
  WarmStandbySlot slot;
  HANDLE job = CreateJobObjectW(nullptr, nullptr);
  if (!job) return slot;
  JOBOBJECT_EXTENDED_LIMIT_INFORMATION jeli{};
  jeli.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
  SetInformationJobObject(job, JobObjectExtendedLimitInformation, &jeli, sizeof(jeli));

  SECURITY_ATTRIBUTES sa{sizeof(SECURITY_ATTRIBUTES), nullptr, TRUE};
  HANDLE in_rd = nullptr, in_wr = nullptr;
  HANDLE out_rd = nullptr, out_wr = nullptr;
  HANDLE err_rd = nullptr, err_wr = nullptr;
  if (!CreatePipe(&in_rd, &in_wr, &sa, kPipeBufferBytes) ||
      !createWinOverlappedPipe(out_rd, out_wr) ||
      !createWinOverlappedPipe(err_rd, err_wr)) {
    if (in_rd) CloseHandle(in_rd);
    if (in_wr) CloseHandle(in_wr);
    if (out_rd) CloseHandle(out_rd);
    if (out_wr) CloseHandle(out_wr);
    if (err_rd) CloseHandle(err_rd);
    if (err_wr) CloseHandle(err_wr);
    CloseHandle(job);
    return slot;
  }
  SetHandleInformation(in_wr, HANDLE_FLAG_INHERIT, 0);

  STARTUPINFOEXW siex{};
  siex.StartupInfo.cb = sizeof(siex);
  siex.StartupInfo.dwFlags = STARTF_USESTDHANDLES | STARTF_USESHOWWINDOW;
  siex.StartupInfo.wShowWindow = SW_HIDE;
  siex.StartupInfo.hStdInput = in_rd;
  siex.StartupInfo.hStdOutput = out_wr;
  siex.StartupInfo.hStdError = err_wr;

  HANDLE inherit_handles[3] = {in_rd, out_wr, err_wr};
  std::sort(std::begin(inherit_handles), std::end(inherit_handles));
  const size_t unique_cnt = static_cast<size_t>(
      std::unique(std::begin(inherit_handles), std::end(inherit_handles)) - std::begin(inherit_handles));

  SIZE_T attr_size = 0;
  InitializeProcThreadAttributeList(nullptr, 1, 0, &attr_size);
  std::vector<unsigned char> attr_buf(attr_size);
  bool attr_ok = false;
  DWORD ext_flag = 0;
  if (!attr_buf.empty() && unique_cnt > 0) {
    siex.lpAttributeList = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(attr_buf.data());
    if (InitializeProcThreadAttributeList(siex.lpAttributeList, 1, 0, &attr_size)) {
      attr_ok = true;
      if (UpdateProcThreadAttribute(siex.lpAttributeList, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST,
                                    inherit_handles, unique_cnt * sizeof(HANDLE), nullptr, nullptr)) {
        ext_flag = EXTENDED_STARTUPINFO_PRESENT;
      }
    }
  }
  if (ext_flag == 0) siex.StartupInfo.cb = sizeof(STARTUPINFOW);

  wchar_t temp_dir[MAX_PATH]{};
  GetTempPathW(MAX_PATH, temp_dir);
  std::wstring cmdline = buildWarmStandbyCommandLine(info);
  // 预热槽是真实子进程，同样必须只继承净化后的环境，不能把宿主密钥留在待命 pwsh 中。
  std::vector<wchar_t> env_block = buildChildEnvironmentBlock({});

  PROCESS_INFORMATION pi{};
  const BOOL ok = CreateProcessW(nullptr, cmdline.data(), nullptr, nullptr, TRUE,
                                 CREATE_NO_WINDOW | CREATE_SUSPENDED | CREATE_UNICODE_ENVIRONMENT | ext_flag,
                                 env_block.data(), temp_dir[0] != L'\0' ? temp_dir : nullptr,
                                 &siex.StartupInfo, &pi);
  if (attr_ok) DeleteProcThreadAttributeList(siex.lpAttributeList);
  CloseHandle(in_rd);
  CloseHandle(out_wr);
  CloseHandle(err_wr);

  if (!ok) {
    CloseHandle(in_wr);
    CloseHandle(out_rd);
    CloseHandle(err_rd);
    CloseHandle(job);
    return slot;
  }

  if (!AssignProcessToJobObject(job, pi.hProcess)) {
    TerminateProcess(pi.hProcess, 1);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    CloseHandle(in_wr);
    CloseHandle(out_rd);
    CloseHandle(err_rd);
    CloseHandle(job);
    return slot;
  }

  const uint64_t ct = queryWinProcessCreationTime(pi.hProcess);
  ResumeThread(pi.hThread);
  CloseHandle(pi.hThread);

  slot.job = job;
  slot.process = pi.hProcess;
  slot.pid = pi.dwProcessId;
  slot.creation_time = ct;
  slot.in_wr = in_wr;
  slot.out_rd = out_rd;
  slot.err_rd = err_rd;
  slot.created_at = std::chrono::steady_clock::now();
  return slot;
}

// 完全访问模式一次性预热待命池：最多常驻 1 个空白 pwsh，60s 闲置自动回收，应用退出零残留
class WinPwshStandbyPool {
public:
  static WinPwshStandbyPool& shared() {
    static WinPwshStandbyPool instance;
    return instance;
  }

  ~WinPwshStandbyPool() { shutdown(); }

  WarmStandbySlot acquireAndRefill(const ShellRuntimeInfo& info) {
    WarmStandbySlot claimed;
    WarmStandbySlot dead_to_free;
    {
      std::scoped_lock lk(mu_);
      if (shutdown_) return {};
      shell_info_ = info;
      if (slot_.valid()) {
        if (slot_.alive()) {
          claimed = slot_.take();
        } else {
          dead_to_free = slot_.take();
        }
      }
      refill_requested_ = true;
      if (!worker_started_) {
        worker_started_ = true;
        worker_ = std::thread([this]() { workerLoop(); });
      }
    }
    cv_.notify_one();
    if (dead_to_free.valid()) dead_to_free.destroy();
    return claimed;
  }

  void shutdown() noexcept {
    WarmStandbySlot leftover;
    std::thread to_join;
    {
      std::scoped_lock lk(mu_);
      if (shutdown_) return;
      shutdown_ = true;
      leftover = slot_.take();
      if (worker_.joinable()) to_join = std::move(worker_);
    }
    cv_.notify_all();
    if (leftover.valid()) leftover.destroy();
    if (to_join.joinable()) {
      if (to_join.get_id() == std::this_thread::get_id()) to_join.detach();
      else to_join.join();
    }
  }

private:
  void workerLoop() {
    using Clock = std::chrono::steady_clock;
    WarmStandbySlot shutdown_leftover;
    while (true) {
      bool need_spawn = false;
      ShellRuntimeInfo info_copy;
      WarmStandbySlot expired;
      {
        std::unique_lock lk(mu_);
        if (shutdown_) {
          shutdown_leftover = slot_.take();
          break;
        }
        if (slot_.valid()) {
          const auto expire_at = slot_.created_at + std::chrono::seconds(kStandbyIdleTtlSec);
          if (Clock::now() >= expire_at || !slot_.alive()) {
            expired = slot_.take();
          } else {
            cv_.wait_until(lk, expire_at, [this]() { return shutdown_ || !slot_.valid(); });
            continue;
          }
        } else if (refill_requested_) {
          refill_requested_ = false;
          need_spawn = true;
          info_copy = shell_info_;
        } else {
          cv_.wait(lk, [this]() { return shutdown_ || refill_requested_; });
          continue;
        }
      }
      if (expired.valid()) expired.destroy();
      if (need_spawn) {
        WarmStandbySlot fresh = spawnWarmStandbySlot(info_copy);
        WarmStandbySlot discard;
        {
          std::scoped_lock lk(mu_);
          if (shutdown_ || slot_.valid()) {
            discard = fresh.take();
          } else if (fresh.valid()) {
            slot_ = fresh.take();
          }
        }
        if (discard.valid()) discard.destroy();
      }
    }
    if (shutdown_leftover.valid()) shutdown_leftover.destroy();
  }

  std::mutex mu_;
  std::condition_variable cv_;
  ShellRuntimeInfo shell_info_;
  WarmStandbySlot slot_;
  bool refill_requested_ = false;
  bool worker_started_ = false;
  bool shutdown_ = false;
  std::thread worker_;
};

}  // namespace

bool createWinOverlappedPipe(HANDLE& out_rd, HANDLE& out_wr) {
  const std::wstring pipe_name =
      L"\\\\.\\pipe\\dsh-proc-" + std::to_wstring(GetCurrentProcessId()) +
      L"-" + utf::utf8ToWide(crypto::randomUuidV4());

  HANDLE rd = CreateNamedPipeW(
      pipe_name.c_str(),
      PIPE_ACCESS_INBOUND | FILE_FLAG_OVERLAPPED | FILE_FLAG_FIRST_PIPE_INSTANCE,
      PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS,
      1,
      kPipeBufferBytes,
      kPipeBufferBytes,
      0,
      nullptr);
  if (rd == INVALID_HANDLE_VALUE) return false;

  SECURITY_ATTRIBUTES sa{sizeof(SECURITY_ATTRIBUTES), nullptr, TRUE};
  HANDLE wr = CreateFileW(
      pipe_name.c_str(),
      GENERIC_WRITE,
      0,
      &sa,
      OPEN_EXISTING,
      FILE_ATTRIBUTE_NORMAL,
      nullptr);
  if (wr == INVALID_HANDLE_VALUE) {
    CloseHandle(rd);
    return false;
  }
  out_rd = rd;
  out_wr = wr;
  return true;
}

uint64_t queryWinProcessCreationTime(HANDLE h_proc) noexcept {
  FILETIME create_t{}, exit_t{}, kernel_t{}, user_t{};
  if (h_proc == nullptr || !GetProcessTimes(h_proc, &create_t, &exit_t, &kernel_t, &user_t)) {
    return 0;
  }
  return fileTimeToU64(create_t);
}

std::shared_ptr<agent::ManagedProcess> createWinManagedProcess(
    HANDLE job,
    HANDLE process,
    DWORD root_pid,
    uint64_t root_creation_time,
    HANDLE out_rd,
    HANDLE err_rd,
    std::optional<std::filesystem::path> temp_script,
    std::function<void()> on_destroy,
    size_t ring_cap) {
  return std::make_shared<WinManagedProcess>(
      job, process, root_pid, root_creation_time, out_rd, err_rd,
      std::move(temp_script), std::move(on_destroy), ring_cap);
}

std::shared_ptr<agent::ManagedProcess> tryAcquireWarmWinPwsh(
    const std::filesystem::path& cwd_dir,
    std::string_view command_utf8,
    size_t max_output_bytes) {
  const auto& info = detectHostShellRuntime();
  if (info.kind != ShellKind::Pwsh7 && info.kind != ShellKind::PowerShell5) {
    return nullptr;
  }
  std::error_code ec;
  if (cwd_dir.empty() || !std::filesystem::is_directory(cwd_dir, ec)) {
    return nullptr;
  }

  // 超长脚本回退常规冷启动临时文件通道，保证 stdin 64KB 缓冲一次写入绝不阻塞
  const std::string cwd_utf8 = utf::wideToUtf8(cwd_dir.wstring());
  if (cwd_utf8.find('\n') != std::string::npos || cwd_utf8.find('\r') != std::string::npos ||
      cwd_utf8.size() + 1 + command_utf8.size() > kStandbyMaxPayloadBytes) {
    return nullptr;
  }

  WarmStandbySlot slot = WinPwshStandbyPool::shared().acquireAndRefill(info);
  if (!slot.valid()) return nullptr;

  // 首行传原始 UTF-8 工作目录（免转义），后续字节直传命令正文，写毕即关写端提供干净 stdin EOF
  std::string payload;
  payload.reserve(cwd_utf8.size() + 1 + command_utf8.size());
  payload.append(cwd_utf8);
  payload.push_back('\n');
  payload.append(command_utf8);

  size_t off = 0;
  bool write_ok = true;
  while (off < payload.size()) {
    DWORD written = 0;
    const DWORD chunk = static_cast<DWORD>(payload.size() - off);
    if (!WriteFile(slot.in_wr, payload.data() + off, chunk, &written, nullptr) || written == 0) {
      write_ok = false;
      break;
    }
    off += static_cast<size_t>(written);
  }
  CloseHandle(slot.in_wr);
  slot.in_wr = nullptr;
  if (!write_ok) {
    slot.destroy();
    return nullptr;
  }

  return createWinManagedProcess(
      slot.job, slot.process, slot.pid, slot.creation_time,
      slot.out_rd, slot.err_rd, std::nullopt, {}, max_output_bytes);
}

void shutdownWinPwshStandbyPool() noexcept {
  WinPwshStandbyPool::shared().shutdown();
}

}  // namespace dsh::exec
