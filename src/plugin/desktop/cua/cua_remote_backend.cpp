#include "plugin/desktop/cua/cua_backend.h"
#include "plugin/desktop/cua/cua_rpc_proto.h"

#include "base/crypto.h"
#include "base/utf.h"

#ifdef _WIN32
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  include <winsock2.h>
#  include <ws2tcpip.h>
#  include <windows.h>
#  include <tlhelp32.h>
#endif

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#ifdef _WIN32
#  include <cwchar>
#endif
#include <fstream>
#include <future>
#include <mutex>
#include <shared_mutex>
#include <sstream>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

namespace dsh::plugin::cua {

namespace {

std::string xmlEscape(std::string_view s) {
  std::string out;
  out.reserve(s.size());
  for (char c : s) {
    if (c == '&') out += "&amp;";
    else if (c == '<') out += "&lt;";
    else if (c == '>') out += "&gt;";
    else if (c == '"') out += "&quot;";
    else out.push_back(c);
  }
  return out;
}

std::string formatSeqFilename(std::string_view prefix, uint64_t seq, std::string_view suffix) {
  std::string num = std::to_string(seq);
  std::string out;
  out.reserve(prefix.size() + 20u + suffix.size());
  out.append(prefix);
  if (num.size() < 20u) out.append(20u - num.size(), '0');
  out.append(num);
  out.append(suffix);
  return out;
}

std::string makeRandomToken64() {
  std::array<uint8_t, 32> raw{};
  if (!crypto::randomBytes(raw)) {
    crypto::secureWipeMemory(raw.data(), raw.size());
    return {};
  }
  const std::string hex = crypto::toHexLower(raw);
  crypto::secureWipeMemory(raw.data(), raw.size());
  return hex;
}

#ifdef _WIN32
// Windows Sandbox 的真实窗口由 RemoteSession 托管；启动器会提前退出，不能把它当活体句柄。
constexpr wchar_t kSandboxSessionExe[] = L"WindowsSandboxRemoteSession.exe";
constexpr wchar_t kSandboxServerExe[] = L"WindowsSandboxServer.exe";

std::vector<DWORD> listProcessPidsByExe(const wchar_t* exe_name) {
  std::vector<DWORD> pids;
  HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
  if (snap == INVALID_HANDLE_VALUE) return pids;
  PROCESSENTRY32W entry{};
  entry.dwSize = sizeof(entry);
  if (Process32FirstW(snap, &entry)) {
    do {
      if (_wcsicmp(entry.szExeFile, exe_name) == 0) pids.push_back(entry.th32ProcessID);
    } while (Process32NextW(snap, &entry));
  }
  CloseHandle(snap);
  return pids;
}

bool isWindowsSandboxWindow(HWND hwnd) {
  if (!IsWindowVisible(hwnd)) return false;
  wchar_t title[256]{};
  const int n = GetWindowTextW(hwnd, title, 256);
  if (n <= 0) return false;
  const std::wstring_view t(title, static_cast<size_t>(n));
  return t.find(L"Windows Sandbox") != std::wstring_view::npos ||
         t.find(L"Windows 沙盒") != std::wstring_view::npos;
}

// 只跟踪本次启动后新出现的 RemoteSession，避免按进程名误杀用户原有的 Windows Sandbox。
std::vector<uintptr_t> openNewWindowsSandboxSessionHandles(const std::vector<DWORD>& baseline) {
  struct Scan {
    std::vector<DWORD> seen;
    std::vector<uintptr_t> handles;
    void add(DWORD pid) {
      if (pid == 0 || std::find(seen.begin(), seen.end(), pid) != seen.end()) return;
      seen.push_back(pid);
      HANDLE h = OpenProcess(PROCESS_TERMINATE | SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
      if (!h) h = OpenProcess(PROCESS_TERMINATE | SYNCHRONIZE, FALSE, pid);
      if (h) handles.push_back(reinterpret_cast<uintptr_t>(h));
    }
  } scan;
  scan.seen = baseline;
  for (DWORD pid : listProcessPidsByExe(kSandboxSessionExe)) scan.add(pid);
  EnumWindows([](HWND hwnd, LPARAM lp) -> BOOL {
    auto& s = *reinterpret_cast<Scan*>(lp);
    if (!isWindowsSandboxWindow(hwnd)) return TRUE;
    DWORD pid = 0;
    GetWindowThreadProcessId(hwnd, &pid);
    s.add(pid);
    return TRUE;
  }, reinterpret_cast<LPARAM>(&scan));
  return scan.handles;
}

// Server 是 VM 生命周期管理进程，必须让它随 RemoteSession 自然退出，不能一并强杀；这里只持有等待句柄。
std::vector<uintptr_t> openNewWindowsSandboxServerHandle(const std::vector<DWORD>& baseline) {
  std::vector<uintptr_t> handles;
  for (DWORD pid : listProcessPidsByExe(kSandboxServerExe)) {
    if (std::find(baseline.begin(), baseline.end(), pid) != baseline.end()) continue;
    HANDLE h = OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!h) h = OpenProcess(SYNCHRONIZE, FALSE, pid);
    if (h) handles.push_back(reinterpret_cast<uintptr_t>(h));
  }
  return handles;
}

bool waitForHandlesSignaled(const std::vector<uintptr_t>& handles, std::chrono::milliseconds timeout) {
  const auto deadline = std::chrono::steady_clock::now() + timeout;
  for (;;) {
    bool all_done = true;
    for (uintptr_t value : handles) {
      if (WaitForSingleObject(reinterpret_cast<HANDLE>(value), 0) == WAIT_TIMEOUT) {
        all_done = false;
        break;
      }
    }
    if (all_done) return true;
    if (std::chrono::steady_clock::now() >= deadline) return false;
    std::this_thread::sleep_for(std::chrono::milliseconds(30));
  }
}

uint64_t processCreationTime(HANDLE process) {
  FILETIME created{}, exited{}, kernel{}, user{};
  if (!GetProcessTimes(process, &created, &exited, &kernel, &user)) return 0;
  ULARGE_INTEGER value{};
  value.LowPart = created.dwLowDateTime;
  value.HighPart = created.dwHighDateTime;
  return value.QuadPart;
}

bool processMatchesIdentity(uint32_t pid, uint64_t created) {
  if (pid == 0 || created == 0) return false;
  HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE, FALSE, pid);
  if (!h) return false;
  const bool same = processCreationTime(h) == created;
  CloseHandle(h);
  return same;
}
#endif

// 沙盒 VM 释放映射有延迟：确认句柄退出后重试删除，避免留下无法启动下一次的孤儿目录。
bool removeSandboxRootWithRetry(const std::filesystem::path& root,
                                std::chrono::milliseconds timeout,
                                std::string* error_out = nullptr) {
  if (root.empty()) return true;
  const auto deadline = std::chrono::steady_clock::now() + timeout;
  std::string last_error;
  for (;;) {
    std::error_code ec;
    std::filesystem::remove_all(root, ec);
    std::error_code check_ec;
    const bool still_exists = std::filesystem::exists(root, check_ec);
    if (!still_exists && !check_ec) return true;
    last_error = ec ? ec.message() : (check_ec ? check_ec.message() : "目录仍然存在");
    if (std::chrono::steady_clock::now() >= deadline) break;
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
  }
  if (error_out) *error_out = last_error;
  return false;
}

}  // namespace

struct RemoteCuaBackend::Impl {
  mutable std::mutex mu;
  CuaConfig cfg;
  std::filesystem::path app_bin_dir;

  std::atomic<CuaSandboxState> state{CuaSandboxState::Stopped};
  std::string status_msg;
  std::string peer_name;
  CuaEnvStatus remote_env;
  std::function<void()> on_status;
  std::function<void(CuaPreviewFrame)> on_preview;

  // 共享 RPC 挂起表（支持 MappedFolder 与 TCP 两种通道复用）
  std::mutex pending_mu;
  uint64_t next_req_id = 1;
  std::unordered_map<uint64_t, std::shared_ptr<std::promise<CuaBackendResponse>>> pending;

  // 远端顺带捎带的外部窗口活动通知缓冲（免额外 RPC 往返，供宿主机注入 <system-reminder>）
  std::mutex notices_mu;
  std::unordered_map<std::string, std::vector<CuaWindowActivityNotice>> remote_notices;

  // 预览流开关状态
  std::atomic<bool> preview_wanted{false};
  std::atomic<int> preview_fps{8};
  uint64_t preview_seq = 1;
  std::atomic<uint64_t> takeover_seq{1};

  // 3A Windows Sandbox 映射目录通道状态
  mutable std::shared_mutex ipc_io_mu;  // 共享写 IPC 文件、独占删除临时目录，杜绝停机期重建已删临时目录
  std::filesystem::path sbx_root;
  std::filesystem::path sbx_ipc_dir;
  std::filesystem::path sbx_wsb_path;
#ifdef _WIN32
  std::vector<uintptr_t> sbx_session_handles;  // 本次启动的 WindowsSandboxRemoteSession 句柄
  std::vector<uintptr_t> sbx_server_handles;  // 本次启动的 WindowsSandboxServer 等待句柄（只等待自然退出，不可强杀）
  std::vector<DWORD> sbx_baseline_session_pids;  // 启动前已有的 RemoteSession，绝不误杀
  std::vector<DWORD> sbx_baseline_server_pids;  // 启动前已有的 Server，用于精确匹配本次子进程
#endif
  // 停止时若 VM 尚未释放映射目录则保留路径，由下一次启动继续回收（仅 lifecycle_mu 下访问）
  std::filesystem::path pending_cleanup_root;

  // 3B 远程/VM 反向 TCP + AES-256-GCM 加密监听通道状态
  std::string auth_token;
  uint16_t listen_port = 0;
  std::string host_ip;
  std::mutex sock_mu;
  uintptr_t listen_sock = ~uintptr_t{0};
  std::shared_ptr<CuaSecureTcpChannel> active_channel;

  std::shared_ptr<CuaSecureTcpChannel> getActiveChannel() {
    std::scoped_lock lk(sock_mu);
    return active_channel;
  }

  // 后台驱动线程与启停生命周期串行锁（防止并发 Promise.all / UI 启停竞态导致重复 worker 崩溃）
  std::mutex lifecycle_mu;
  std::string active_backend_kind;  // 仅在 lifecycle_mu 下读写，区分 windows_sandbox / remote_agent
  std::string active_bind_host;     // 仅在 lifecycle_mu 下读写，检测 remote_bind_host 变更
  std::atomic<uint64_t> lifecycle_gen{0};
  std::atomic<bool> stop_flag{false};
  std::atomic<bool> shut_down{false};
  std::thread worker;

  Impl() {
    auth_token = makeRandomToken64();
    host_ip = detectPreferredHostIpv4();
  }

  ~Impl() {
    std::scoped_lock llk(lifecycle_mu);
    stopAllLocked();
    if (!auth_token.empty()) crypto::secureWipeMemory(auth_token.data(), auth_token.size());
  }

  void notifyStatus() {
    std::function<void()> cb;
    {
      std::scoped_lock lk(mu);
      cb = on_status;
    }
    if (cb) cb();
  }

  void setState(CuaSandboxState st, std::string msg) {
    state.store(st, std::memory_order_release);
    {
      std::scoped_lock lk(mu);
      status_msg = std::move(msg);
    }
    notifyStatus();
  }

  void failAllPending(const std::string& code, const std::string& msg) {
    std::unordered_map<uint64_t, std::shared_ptr<std::promise<CuaBackendResponse>>> drained;
    {
      std::scoped_lock lk(pending_mu);
      drained.swap(pending);
    }
    for (auto& [_, p] : drained) {
      CuaBackendResponse r;
      r.ok = false;
      r.error_code = code;
      r.error_message = msg;
      r.output = code + ": " + msg;
      try { p->set_value(std::move(r)); } catch (...) {}
    }
  }

  void deliverPending(uint64_t id, CuaBackendResponse resp) {
    std::shared_ptr<std::promise<CuaBackendResponse>> prom;
    {
      std::scoped_lock lk(pending_mu);
      auto it = pending.find(id);
      if (it != pending.end()) {
        prom = std::move(it->second);
        pending.erase(it);
      }
    }
    if (prom) {
      try { prom->set_value(std::move(resp)); } catch (...) {}
    }
  }

  void pushPreviewFrame(int w, int h, std::vector<uint8_t> jpg, std::string title) {
    std::function<void(CuaPreviewFrame)> cb;
    {
      std::scoped_lock lk(mu);
      cb = on_preview;
    }
    if (!cb || jpg.empty()) return;
    CuaPreviewFrame pf;
    pf.seq = ++preview_seq;
    pf.width = w;
    pf.height = h;
    pf.jpeg_bytes = std::move(jpg);
    pf.target_title = std::move(title);
    cb(std::move(pf));
  }

  std::filesystem::path currentIpcDir() const {
    std::scoped_lock lk(mu);
    return sbx_ipc_dir;
  }

#ifdef _WIN32
  // 把本实例持有的真实进程身份写入映射目录；宿主意外退出后，下一次启动可凭 PID + 创建时间精确续接。
  // 仅在尚未启动 worker 或持有 mu 时调用。
  void writeSandboxOwnerFile(const std::filesystem::path& root) {
    if (root.empty()) return;
    nlohmann::json record;
    record["owner_pid"] = static_cast<uint32_t>(GetCurrentProcessId());
    record["owner_created"] = processCreationTime(GetCurrentProcess());
    record["sessions"] = nlohmann::json::array();
    for (uintptr_t value : sbx_session_handles) {
      HANDLE h = reinterpret_cast<HANDLE>(value);
      record["sessions"].push_back({{"pid", static_cast<uint32_t>(GetProcessId(h))},
                                      {"created", processCreationTime(h)}});
    }
    (void)writeJsonAtomic(root / "owner.json", record);
  }

  // 在沙盒就绪后、暴露 Connected 状态前调用，保证停止时已有可精确终止的窗口进程句柄。
  void captureSandboxSessionHandles() {
    std::vector<DWORD> baseline;
    std::vector<DWORD> baseline_server;
    {
      std::scoped_lock lk(mu);
      if (stop_flag.load(std::memory_order_acquire)) return;
      baseline = sbx_baseline_session_pids;
      baseline_server = sbx_baseline_server_pids;
    }
    auto opened = openNewWindowsSandboxSessionHandles(baseline);
    auto servers = openNewWindowsSandboxServerHandle(baseline_server);
    if (opened.empty() && servers.empty()) return;
    std::scoped_lock lk(mu);
    if (stop_flag.load(std::memory_order_acquire)) {
      for (uintptr_t h : opened) CloseHandle(reinterpret_cast<HANDLE>(h));
      for (uintptr_t h : servers) CloseHandle(reinterpret_cast<HANDLE>(h));
      return;
    }
    sbx_session_handles.insert(sbx_session_handles.end(), opened.begin(), opened.end());
    sbx_server_handles.insert(sbx_server_handles.end(), servers.begin(), servers.end());
    writeSandboxOwnerFile(sbx_root);
  }
#endif

#ifdef _WIN32
  // 清理先前失败/崩溃遗留的本应用映射目录。活动实例按 owner 身份跳过；确认 owner 已死的旧会话按身份终止后重试删除。
  bool cleanupOrphanSandboxRoots(std::string* err_out) {
    std::error_code ec;
    const auto base = std::filesystem::temp_directory_path(ec);
    if (ec) return true;
    std::filesystem::directory_iterator it(base, std::filesystem::directory_options::skip_permission_denied, ec);
    const std::filesystem::directory_iterator end;
    for (; !ec && it != end; it.increment(ec)) {
      std::error_code type_ec;
      if (!it->is_directory(type_ec)) continue;
      if (it->path().filename().wstring().rfind(L"dsh_cua_sbx_", 0) != 0) continue;
      if (!std::filesystem::is_regular_file(it->path() / "dsh_cua.wsb", type_ec) ||
          !std::filesystem::is_directory(it->path() / "ipc", type_ec)) continue;

      std::vector<uint8_t> raw;
      uint32_t owner_pid = 0;
      uint64_t owner_created = 0;
      std::vector<std::pair<uint32_t, uint64_t>> sessions;
      if (readFileBytes(it->path() / "owner.json", raw)) {
        try {
          const auto owner = nlohmann::json::parse(raw.begin(), raw.end());
          owner_pid = owner.value("owner_pid", uint32_t{0});
          owner_created = owner.value("owner_created", uint64_t{0});
          for (const auto& s : owner.value("sessions", nlohmann::json::array())) {
            if (s.is_object()) sessions.emplace_back(s.value("pid", uint32_t{0}), s.value("created", uint64_t{0}));
          }
        } catch (...) {
          owner_pid = 0;
          owner_created = 0;
          sessions.clear();
        }
      }
      // 另一个仍在运行的 DSH 实例拥有该沙盒，不能碰它。
      if (processMatchesIdentity(owner_pid, owner_created)) continue;
      if (owner_pid != 0 && owner_created != 0) {
        // owner 已死：只终止身份仍匹配的已登记 RemoteSession；Server 会随它自然退出，VM 随后释放目录。
        for (auto [pid, created] : sessions) {
          if (!processMatchesIdentity(pid, created)) continue;
          HANDLE h = OpenProcess(PROCESS_TERMINATE | SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
          if (!h) continue;
          (void)TerminateProcess(h, 1);
          (void)WaitForSingleObject(h, 3000);
          CloseHandle(h);
        }
        std::string detail;
        if (!removeSandboxRootWithRetry(it->path(), std::chrono::seconds(15), &detail)) {
          if (err_out) {
            *err_out = "Windows Sandbox 残余映射目录无法回收: " +
                        utf::wideToUtf8(it->path().filename().wstring()) + " (" + detail + ")";
          }
          return false;
        }
      } else {
        // 没有 owner 记录只能是旧版本残留或未完成初始化；仅在目录未被占用时删除，否则拒绝再拉起新 VM。
        std::error_code remove_ec;
        std::filesystem::remove_all(it->path(), remove_ec);
        std::error_code check_ec;
        if (std::filesystem::exists(it->path(), check_ec) || check_ec) {
          if (err_out) {
            *err_out = "发现无法识别归属的 Windows Sandbox 临时目录，请先关闭残留的 Windows Sandbox 窗口: " +
                        utf::wideToUtf8(it->path().filename().wstring());
          }
          return false;
        }
      }
    }
    return true;
  }
#endif

  // 上一次停止未删掉的根目录先重试；仍被占用时拒绝再拉起新沙盒，避免两个 VM 相互卡住。
  bool ensureNoPendingCleanup(std::string* err_out) {
    if (pending_cleanup_root.empty()) return true;
    std::string err;
    if (!removeSandboxRootWithRetry(pending_cleanup_root, std::chrono::seconds(2), &err)) {
      if (err_out) {
        *err_out = "上次 Windows Sandbox 临时映射目录仍无法释放: " +
                    utf::wideToUtf8(pending_cleanup_root.filename().wstring()) + " (" + err + ")";
      }
      return false;
    }
    pending_cleanup_root.clear();
    return true;
  }

  void syncStreamCtrl() {
    if (stop_flag.load(std::memory_order_acquire)) return;
    const nlohmann::json ctrl = {{"enable", preview_wanted.load(std::memory_order_acquire)},
                                 {"fps", preview_fps.load(std::memory_order_acquire)},
                                 {"max_width", 960},
                                 {"jpeg_quality", 72}};
    {
      std::shared_lock iolk(ipc_io_mu);
      if (stop_flag.load(std::memory_order_acquire)) return;
      const auto ipc_dir = currentIpcDir();
      if (!ipc_dir.empty()) {
        (void)writeJsonAtomic(ipc_dir / "stream_ctrl.json", ctrl);
        return;
      }
    }
#ifdef _WIN32
    if (auto ch = getActiveChannel()) {
      const std::string s = ctrl.dump();
      (void)ch->sendFrame(CuaRpcFrameType::StreamCtrl,
                          std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(s.data()), s.size()));
    }
#endif
  }

  // ---- 3A: Windows Sandbox 映射目录零端口通道 ----
  // 须在持有 lifecycle_mu 时启动进程与 worker，随后在锁外等待连入（避免 25s 等待阻塞并发 stop()）
  bool startWindowsSandboxLocked(std::unique_lock<std::mutex>& lifecycle_lk,
                                 std::string_view workspace_root,
                                 std::string* err_out,
                                 std::stop_token stop = {}) {
#ifdef _WIN32
    if (!isWindowsSandboxInstalled()) {
      const std::string msg =
          "Windows Sandbox 未启用。请以管理员运行: dism /online /enable-feature /featurename:Containers-DisposableClientVM /all";
      setState(CuaSandboxState::Error, msg);
      if (err_out) *err_out = msg;
      return false;
    }
    std::string cleanup_err;
    if (!ensureNoPendingCleanup(&cleanup_err)) {
      setState(CuaSandboxState::Error, cleanup_err);
      if (err_out) *err_out = cleanup_err;
      return false;
    }
    if (!cleanupOrphanSandboxRoots(&cleanup_err)) {
      setState(CuaSandboxState::Error, cleanup_err);
      if (err_out) *err_out = cleanup_err;
      return false;
    }
    std::filesystem::path bin_dir_snap;
    std::string mount_mode;
    {
      std::scoped_lock lk(mu);
      bin_dir_snap = app_bin_dir;
      mount_mode = cfg.sandbox_workspace_mount;
    }
    const std::filesystem::path agent_exe = bin_dir_snap / "dsh_cua_agent.exe";
    std::error_code ec;
    if (!std::filesystem::is_regular_file(agent_exe, ec)) {
      const std::string msg = "未找到隔离代理可执行文件: " + utf::wideToUtf8(agent_exe.wstring());
      setState(CuaSandboxState::Error, msg);
      if (err_out) *err_out = msg;
      return false;
    }

    const std::filesystem::path root_dir =
        std::filesystem::temp_directory_path(ec) / ("dsh_cua_sbx_" + crypto::randomUuidV4().substr(0, 8));
    const std::filesystem::path stage_bin_dir = root_dir / "bin";
    const std::filesystem::path ipc_dir = root_dir / "ipc";
    const std::filesystem::path wsb_path = root_dir / "dsh_cua.wsb";
    {
      std::scoped_lock lk(mu);
      sbx_root = root_dir;
      sbx_ipc_dir = ipc_dir;
      sbx_wsb_path = wsb_path;
    }
    std::filesystem::create_directories(stage_bin_dir, ec);
    std::filesystem::create_directories(ipc_dir, ec);
    writeSandboxOwnerFile(root_dir);

    // 独立暂存代理程序与 MSVC C++ 运行时 DLL（纯净 Windows Sandbox 默认无 vcruntime140/msvcp140，且避免暴露宿主整个程序目录）
    wchar_t sys_dir[MAX_PATH]{};
    GetSystemDirectoryW(sys_dir, MAX_PATH);
    const std::filesystem::path sys_dir_path(sys_dir);
    std::filesystem::copy_file(agent_exe, stage_bin_dir / "dsh_cua_agent.exe",
                               std::filesystem::copy_options::overwrite_existing, ec);
    if (ec) {
      const std::string msg = "暂存隔离代理文件失败: " + ec.message();
      setState(CuaSandboxState::Error, msg);
      if (err_out) *err_out = msg;
      return false;
    }
    static constexpr const wchar_t* kMsvcRuntimeDlls[] = {
        L"vcruntime140.dll",
        L"vcruntime140_1.dll",
        L"msvcp140.dll",
        L"msvcp140_atomic_wait.dll",
    };
    for (const wchar_t* dll : kMsvcRuntimeDlls) {
      std::error_code dll_ec;
      const auto local_dll = bin_dir_snap / dll;
      const auto src_dll = std::filesystem::is_regular_file(local_dll, dll_ec) ? local_dll : (sys_dir_path / dll);
      if (std::filesystem::is_regular_file(src_dll, dll_ec)) {
        std::filesystem::copy_file(src_dll, stage_bin_dir / dll,
                                   std::filesystem::copy_options::overwrite_existing, dll_ec);
      }
    }

    std::ostringstream wsb;
    wsb << "<Configuration>\n"
        << "  <VGpu>Enable</VGpu>\n"
        << "  <Networking>Enable</Networking>\n"
        << "  <AudioInput>Disable</AudioInput>\n"
        << "  <VideoInput>Disable</VideoInput>\n"
        << "  <ProtectedClient>Disable</ProtectedClient>\n"
        << "  <MappedFolders>\n"
        << "    <MappedFolder>\n"
        << "      <HostFolder>" << xmlEscape(utf::wideToUtf8(stage_bin_dir.wstring())) << "</HostFolder>\n"
        << "      <SandboxFolder>C:\\DSH-CUA\\bin</SandboxFolder>\n"
        << "      <ReadOnly>true</ReadOnly>\n"
        << "    </MappedFolder>\n"
        << "    <MappedFolder>\n"
        << "      <HostFolder>" << xmlEscape(utf::wideToUtf8(ipc_dir.wstring())) << "</HostFolder>\n"
        << "      <SandboxFolder>C:\\DSH-CUA\\ipc</SandboxFolder>\n"
        << "      <ReadOnly>false</ReadOnly>\n"
        << "    </MappedFolder>\n";
    if (!workspace_root.empty() && mount_mode != "none" &&
        std::filesystem::is_directory(utf::utf8ToWide(workspace_root), ec)) {
      wsb << "    <MappedFolder>\n"
          << "      <HostFolder>" << xmlEscape(workspace_root) << "</HostFolder>\n"
          << "      <SandboxFolder>C:\\Workspace</SandboxFolder>\n"
          << "      <ReadOnly>" << (mount_mode == "readwrite" ? "false" : "true") << "</ReadOnly>\n"
          << "    </MappedFolder>\n";
    }
    wsb << "  </MappedFolders>\n"
        << "  <LogonCommand>\n"
        << "    <Command>C:\\DSH-CUA\\bin\\dsh_cua_agent.exe --ipc-dir C:\\DSH-CUA\\ipc</Command>\n"
        << "  </LogonCommand>\n"
        << "</Configuration>\n";

    {
      std::ofstream ofs(wsb_path, std::ios::binary | std::ios::trunc);
      ofs << wsb.str();
    }

    std::wstring cmd = L"\"" + (sys_dir_path / L"WindowsSandbox.exe").wstring() + L"\" \"" +
                       wsb_path.wstring() + L"\"";
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_SHOWNOACTIVATE;
    PROCESS_INFORMATION pi{};
    const std::vector<DWORD> baseline_session_pids = listProcessPidsByExe(kSandboxSessionExe);
    const std::vector<DWORD> baseline_server_pids = listProcessPidsByExe(kSandboxServerExe);
    // WindowsSandboxRemoteSession 可能拒绝加入调用方 Job；采用启动前基线 + 就绪后精确句柄，
    // 并把身份写入 owner.json，供宿主意外退出后的下一次启动恢复。
    if (!CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi)) {
      const std::string msg = "启动 WindowsSandbox.exe 失败 (err=" + std::to_string(GetLastError()) + ")";
      setState(CuaSandboxState::Error, msg);
      if (err_out) *err_out = msg;
      return false;
    }
    {
      std::scoped_lock lk(mu);
      sbx_baseline_session_pids = baseline_session_pids;
      sbx_baseline_server_pids = baseline_server_pids;
    }
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);

    stop_flag.store(false, std::memory_order_release);
    const uint64_t my_gen = lifecycle_gen.fetch_add(1, std::memory_order_acq_rel) + 1u;
    active_backend_kind = "windows_sandbox";
    active_bind_host.clear();
    setState(CuaSandboxState::WaitingForAgent, "正在启动 Windows Sandbox，等待隔离代理就绪...");
    worker = std::thread([this, ipc_dir]() { runMappedFolderLoop(ipc_dir); });
    lifecycle_lk.unlock();

    return waitSandboxConnected(my_gen, err_out, stop);
#else
    (void)lifecycle_lk;
    (void)workspace_root;
    (void)stop;
    if (err_out) *err_out = "Windows Sandbox is only supported on Windows";
    return false;
#endif
  }

  bool waitSandboxConnected(uint64_t expected_gen, std::string* err_out, std::stop_token stop) {
    // 等待最多 45 秒让沙盒完成首次启动并回写 agent_ready.json（支持 stop_token 与并发 stop() 立即取消）
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(45);
    while (std::chrono::steady_clock::now() < deadline) {
      if (stop_flag.load(std::memory_order_acquire) ||
          lifecycle_gen.load(std::memory_order_acquire) != expected_gen) {
        if (err_out) *err_out = "Windows Sandbox 启动已中止";
        return false;
      }
      if (stop.stop_requested()) {
        if (err_out) *err_out = "Windows Sandbox 启动已取消";
        return false;
      }
      if (state.load(std::memory_order_acquire) == CuaSandboxState::Connected) return true;
      std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    if (!stop_flag.load(std::memory_order_acquire) &&
        lifecycle_gen.load(std::memory_order_acquire) == expected_gen &&
        state.load(std::memory_order_acquire) == CuaSandboxState::Connected) {
      return true;
    }
    const std::string msg = "Windows Sandbox 启动超时（仍可在后台继续等待其连入）";
    if (err_out) *err_out = msg;
    return false;
  }

  void runMappedFolderLoop(std::filesystem::path ipc_dir) {
    auto last_preview_write = std::filesystem::file_time_type::min();
    auto last_hb_seen = std::chrono::steady_clock::now();
    std::error_code ec;

    while (!stop_flag.load(std::memory_order_acquire)) {
      try {
      // 1) 检查就绪握手文件 agent_ready.json
      const auto ready_file = ipc_dir / "agent_ready.json";
      if (state.load(std::memory_order_acquire) != CuaSandboxState::Connected &&
          std::filesystem::is_regular_file(ready_file, ec)) {
        std::vector<uint8_t> raw;
        if (readFileBytes(ready_file, raw) && !raw.empty()) {
          try {
            const auto j = nlohmann::json::parse(raw.begin(), raw.end());
            if (stop_flag.load(std::memory_order_acquire)) break;
            {
              std::scoped_lock lk(mu);
              peer_name = j.value("host_name", std::string{"WindowsSandbox"});
              if (j.contains("env")) remote_env = deserializeEnvStatus(j["env"]);
            }
            last_hb_seen = std::chrono::steady_clock::now();
            captureSandboxSessionHandles();
            setState(CuaSandboxState::Connected, "已连接 Windows Sandbox");
            syncStreamCtrl();
          } catch (...) {}
        }
      }

      // 2) 扫描已完成的 RPC 响应文件 resp_<id>.bin（使用 UTF-8 宽字符转换避免非 ANSI 文件名抛异常）
      for (const auto& entry : std::filesystem::directory_iterator(ipc_dir, ec)) {
        if (!entry.is_regular_file(ec)) continue;
        const std::string fn = utf::wideToUtf8(entry.path().filename().wstring());
        if (fn.starts_with("resp_") && fn.ends_with(".bin")) {
          std::vector<uint8_t> bytes;
          if (readFileBytes(entry.path(), bytes)) {
            std::filesystem::remove(entry.path(), ec);
            uint64_t rid = 0;
            CuaBackendResponse resp;
            if (deserializeBackendResponse(bytes, rid, resp)) {
              deliverPending(rid, std::move(resp));
            }
          }
        }
      }

      // 3) 按需读取单槽预览图 preview.jpg，并解析 JPEG SOF 头获取真实像素宽高供画中画精确映射坐标
      if (preview_wanted.load(std::memory_order_acquire)) {
        const auto pf = ipc_dir / "preview.jpg";
        if (std::filesystem::is_regular_file(pf, ec)) {
          const auto wt = std::filesystem::last_write_time(pf, ec);
          if (!ec && wt != last_preview_write) {
            std::vector<uint8_t> jpg;
            if (readFileBytes(pf, jpg) && !jpg.empty()) {
              last_preview_write = wt;
              int jw = 0, jh = 0;
              if (jpg.size() > 16 && jpg[0] == 0xFF && jpg[1] == 0xD8) {
                size_t pos = 2;
                while (pos + 9 < jpg.size()) {
                  if (jpg[pos] != 0xFF) break;
                  const uint8_t mk = jpg[pos + 1];
                  if (mk == 0xD9 || mk == 0xDA) break;
                  const uint16_t seg_len = static_cast<uint16_t>((jpg[pos + 2] << 8) | jpg[pos + 3]);
                  if (seg_len < 2 || pos + 2 + seg_len > jpg.size()) break;
                  if ((mk >= 0xC0 && mk <= 0xC3) && seg_len >= 7) {
                    jh = (jpg[pos + 5] << 8) | jpg[pos + 6];
                    jw = (jpg[pos + 7] << 8) | jpg[pos + 8];
                    break;
                  }
                  pos += 2 + seg_len;
                }
              }
              pushPreviewFrame(jw, jh, std::move(jpg), "Windows Sandbox");
            }
          }
        }
      }

      // 4) 检测沙盒心跳文件（15 秒无更新判定离线）
      if (state.load(std::memory_order_acquire) == CuaSandboxState::Connected) {
        const auto hb = ipc_dir / "heartbeat.ts";
        if (std::filesystem::is_regular_file(hb, ec)) {
          const auto wt = std::filesystem::last_write_time(hb, ec);
          if (!ec) {
            const auto age = std::chrono::file_clock::now() - wt;
            if (age < std::chrono::seconds(15)) last_hb_seen = std::chrono::steady_clock::now();
          }
        }
        if (std::chrono::steady_clock::now() - last_hb_seen > std::chrono::seconds(18)) {
          failAllPending("SANDBOX_DISCONNECTED", "Windows Sandbox heartbeat timed out");
          setState(CuaSandboxState::Stopped, "Windows Sandbox 已关闭或断开连接");
          break;
        }
      }
      } catch (...) {
      }

      std::this_thread::sleep_for(std::chrono::milliseconds(12));
    }
  }

  // ---- 3B: 远程 / Hyper-V VM 反向 TCP + AES-256-GCM 加密通道 ----
  bool startTcpListener(std::string* err_out) {
#ifdef _WIN32
    if (!ensureWinsockInit()) {
      if (err_out) *err_out = "WSAStartup failed";
      return false;
    }
    bool token_ready = false;
    {
      std::scoped_lock lk(mu);
      if (auth_token.size() < 64) auth_token = makeRandomToken64();
      token_ready = (auth_token.size() >= 64);
    }
    if (!token_ready) {
      const std::string msg = "CSPRNG 生成加密配对令牌失败，拒绝启动明文或弱口令监听";
      setState(CuaSandboxState::Error, msg);
      if (err_out) *err_out = msg;
      return false;
    }
    const std::string bind_host = [&]() {
      std::scoped_lock lk(mu);
      return trimAscii(cfg.remote_bind_host);
    }();
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    if (bind_host.empty() || bind_host == "0.0.0.0") {
      addr.sin_addr.s_addr = INADDR_ANY;
    } else if (inet_pton(AF_INET, bind_host.c_str(), &addr.sin_addr) != 1) {
      const std::string msg = "无效的 remote_bind_host IPv4 地址: " + bind_host;
      setState(CuaSandboxState::Error, msg);
      if (err_out) *err_out = msg;
      return false;
    }

    SOCKET ls = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (ls == INVALID_SOCKET) {
      if (err_out) *err_out = "Failed to create TCP listener socket";
      return false;
    }
    // Windows 上启用 SO_EXCLUSIVEADDRUSE 防止本地其他进程抢绑同一监听端口（端口占用时自动回退系统临时端口）
    int excl = 1;
    setsockopt(ls, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, reinterpret_cast<const char*>(&excl), sizeof(excl));
    addr.sin_port = htons(19471);
    if (bind(ls, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
      addr.sin_port = 0;  // 端口被占用时回退系统随机高端口
      if (bind(ls, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
        closesocket(ls);
        const std::string msg = "Failed to bind TCP listener on " + (bind_host.empty() ? "0.0.0.0" : bind_host);
        setState(CuaSandboxState::Error, msg);
        if (err_out) *err_out = msg;
        return false;
      }
    }
    if (listen(ls, 2) != 0) {
      closesocket(ls);
      if (err_out) *err_out = "listen() failed";
      return false;
    }
    sockaddr_in bound{};
    int blen = sizeof(bound);
    getsockname(ls, reinterpret_cast<sockaddr*>(&bound), &blen);
    {
      std::scoped_lock lk(mu);
      listen_port = ntohs(bound.sin_port);
      host_ip = (!bind_host.empty() && bind_host != "0.0.0.0") ? bind_host : detectPreferredHostIpv4();
    }
    {
      std::scoped_lock lk(sock_mu);
      listen_sock = static_cast<uintptr_t>(ls);
      active_channel.reset();
    }

    stop_flag.store(false, std::memory_order_release);
    lifecycle_gen.fetch_add(1, std::memory_order_acq_rel);
    active_backend_kind = "remote_agent";
    active_bind_host = bind_host;
    setState(CuaSandboxState::WaitingForAgent, "等待远程/VM 中的 dsh_cua_agent.exe 连入（AES-256-GCM 强制加密）...");
    worker = std::thread([this]() { runTcpServerLoop(); });
    return true;
#else
    if (err_out) *err_out = "Remote agent is only supported on Windows";
    return false;
#endif
  }

  void runTcpServerLoop() {
#ifdef _WIN32
    while (!stop_flag.load(std::memory_order_acquire)) {
      try {
      SOCKET ls = INVALID_SOCKET;
      {
        std::scoped_lock lk(sock_mu);
        ls = static_cast<SOCKET>(listen_sock);
      }
      if (ls == INVALID_SOCKET) break;

      fd_set rfds;
      FD_ZERO(&rfds);
      FD_SET(ls, &rfds);
      timeval tv{0, 250'000};
      if (select(0, &rfds, nullptr, nullptr, &tv) <= 0) continue;

      SOCKET cs = accept(ls, nullptr, nullptr);
      if (cs == INVALID_SOCKET) continue;

      // 3 秒内必须完成双向 Nonce+HMAC 鉴权与 HKDF-SHA256 会话密钥协商，未通过立即断连（零明文回退）
      std::string expected_tok;
      {
        std::scoped_lock lk(mu);
        expected_tok = auth_token;
      }
      auto ch = std::make_shared<CuaSecureTcpChannel>();
      std::string connected_peer;
      CuaEnvStatus connected_env;
      const bool hs_ok = ch->handshakeAsHost(
          static_cast<uintptr_t>(cs), expected_tok, connected_peer, connected_env, 3000);
      if (!expected_tok.empty()) crypto::secureWipeMemory(expected_tok.data(), expected_tok.size());
      if (!hs_ok) {
        continue;  // ch 析构自动关闭 cs 并擦除密钥
      }
      if (stop_flag.load(std::memory_order_acquire)) {
        ch->close(false);
        break;
      }

      {
        std::scoped_lock lk(mu);
        peer_name = connected_peer;
        remote_env = connected_env;
      }
      {
        std::scoped_lock lk(sock_mu);
        active_channel = ch;
      }
      setState(CuaSandboxState::Connected, "已连接远程代理（AES-256-GCM）· " + connected_peer);
      syncStreamCtrl();

      // 加密接收循环：无论是否持续收到 PreviewFrame 均每 5 秒发送 Ping 保活，防止远端代理 20s 无下行帧断连
      auto last_ping = std::chrono::steady_clock::now();
      auto last_rx = std::chrono::steady_clock::now();
      while (!stop_flag.load(std::memory_order_acquire)) {
        CuaRpcFrame fr;
        const CuaRecvStatus st = ch->recvFrame(fr, 1000);
        if (st == CuaRecvStatus::ClosedOrError) break;
        const auto now = std::chrono::steady_clock::now();
        if (st == CuaRecvStatus::Ok) {
          last_rx = now;
          if (fr.type == CuaRpcFrameType::Shutdown) {
            break;
          } else if (fr.type == CuaRpcFrameType::RpcResp) {
            uint64_t rid = 0;
            CuaBackendResponse resp;
            if (deserializeBackendResponse(fr.payload, rid, resp)) {
              deliverPending(rid, std::move(resp));
            }
          } else if (fr.type == CuaRpcFrameType::PreviewFrame) {
            nlohmann::json pj;
            std::vector<uint8_t> jpg;
            if (unpackJsonAndBlob(fr.payload, pj, jpg) && pj.is_object()) {
              try {
                pushPreviewFrame(pj.value("width", 0), pj.value("height", 0), std::move(jpg),
                                 pj.value("title", connected_peer));
              } catch (...) {
              }
            }
          } else if (fr.type == CuaRpcFrameType::Ping) {
            if (!ch->sendFrame(CuaRpcFrameType::Pong, {})) break;
          }
        } else if (now - last_rx >= std::chrono::seconds(15)) {
          break;
        }
        if (now - last_ping >= std::chrono::seconds(5)) {
          last_ping = now;
          if (!ch->sendFrame(CuaRpcFrameType::Ping, {})) break;
        }
      }

      ch->close(false);
      {
        std::scoped_lock lk(sock_mu);
        if (active_channel == ch) active_channel.reset();
      }
      failAllPending("SANDBOX_DISCONNECTED", "Remote CUA agent disconnected");
      if (!stop_flag.load(std::memory_order_acquire)) {
        setState(CuaSandboxState::WaitingForAgent, "远程代理已断开，等待重新连入...");
      }
      } catch (...) {
      }
    }
#endif
  }

  void stopAllLocked() {
    // 1) 先推进代次并停止投递；状态等真实窗口与映射目录回收后再收口，避免提前报告 Stopped。
    stop_flag.store(true, std::memory_order_release);
    lifecycle_gen.fetch_add(1, std::memory_order_acq_rel);

    std::filesystem::path ipc_dir_to_stop;
    std::filesystem::path root_to_remove;
#ifdef _WIN32
    std::vector<uintptr_t> session_handles;
    std::vector<uintptr_t> server_handles;
    std::vector<DWORD> baseline_session_pids;
    std::vector<DWORD> baseline_server_pids;
#endif
    {
      std::scoped_lock lk(mu);
      ipc_dir_to_stop = std::move(sbx_ipc_dir);
      sbx_ipc_dir.clear();
      root_to_remove = std::move(sbx_root);
      sbx_root.clear();
      sbx_wsb_path.clear();
      peer_name.clear();
      listen_port = 0;
#ifdef _WIN32
      session_handles = std::move(sbx_session_handles);
      sbx_session_handles.clear();
      server_handles = std::move(sbx_server_handles);
      sbx_server_handles.clear();
      baseline_session_pids = std::move(sbx_baseline_session_pids);
      sbx_baseline_session_pids.clear();
      baseline_server_pids = std::move(sbx_baseline_server_pids);
      sbx_baseline_server_pids.clear();
#endif
    }
    if (root_to_remove.empty()) root_to_remove = std::move(pending_cleanup_root);
    pending_cleanup_root.clear();
    if (!ipc_dir_to_stop.empty()) {
      std::error_code ec;
      if (std::filesystem::is_directory(ipc_dir_to_stop, ec)) {
        (void)writeJsonAtomic(ipc_dir_to_stop / "shutdown.flag", {{"shutdown", true}});
        // 代理回执只是礼貌等待；即使代理卡死，稍后仍会对已登记的真实窗口进程执行回收。
        const auto ack_deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(600);
        while (std::chrono::steady_clock::now() < ack_deadline &&
               !std::filesystem::is_regular_file(ipc_dir_to_stop / "agent_stopping.json", ec)) {
          ec.clear();
          std::this_thread::sleep_for(std::chrono::milliseconds(15));
        }
      }
    }
#ifdef _WIN32
    std::shared_ptr<CuaSecureTcpChannel> ch_to_close;
    {
      std::scoped_lock lk(sock_mu);
      ch_to_close = std::move(active_channel);
    }
    if (ch_to_close) ch_to_close->close(true);
#endif
    // 2) 等待 worker 退出后再关闭 listen_sock 并清空对端元数据，杜绝停机期状态回跳与残留
    if (worker.joinable()) worker.join();
    {
      std::scoped_lock lk(mu);
      peer_name.clear();
      remote_env = {};
    }
#ifdef _WIN32
    {
      std::scoped_lock lk(sock_mu);
      if (listen_sock != static_cast<uintptr_t>(INVALID_SOCKET)) {
        closesocket(static_cast<SOCKET>(listen_sock));
        listen_sock = static_cast<uintptr_t>(INVALID_SOCKET);
      }
    }
#endif
    // 3) 所有入口均已关闭后统一释放残留挂起请求，避免竞态入队导致 30~60s 挂死
    failAllPending("CANCELLED", "Sandbox backend stopped");
    {
      std::scoped_lock nlk(notices_mu);
      remote_notices.clear();
    }
    bool processes_closed = true;
#ifdef _WIN32
    // 若就绪时捕获存在竞争，这里按启动前快照补扫一次；匹配不到旧实例，绝不误杀其他沙盒窗口。
    if (session_handles.empty()) {
      auto late = openNewWindowsSandboxSessionHandles(baseline_session_pids);
      session_handles.insert(session_handles.end(), late.begin(), late.end());
    }
    if (server_handles.empty()) {
      auto late = openNewWindowsSandboxServerHandle(baseline_server_pids);
      server_handles.insert(server_handles.end(), late.begin(), late.end());
    }
    for (uintptr_t value : session_handles) {
      HANDLE hp = reinterpret_cast<HANDLE>(value);
      if (WaitForSingleObject(hp, 0) == WAIT_TIMEOUT) (void)TerminateProcess(hp, 1);
    }
    if (!waitForHandlesSignaled(session_handles, std::chrono::seconds(3))) processes_closed = false;
    // Server 是 VM 的正常关闭通道，只等它随窗口进程退出；强杀会把 vmwp/vmmem 留在僵尸状态并锁死映射目录。
    if (!waitForHandlesSignaled(server_handles, std::chrono::seconds(5))) processes_closed = false;
    for (uintptr_t value : session_handles) CloseHandle(reinterpret_cast<HANDLE>(value));
    for (uintptr_t value : server_handles) CloseHandle(reinterpret_cast<HANDLE>(value));
#endif
    std::string cleanup_detail;
    bool root_removed = true;
    if (!root_to_remove.empty()) {
      // VM 退出后映射句柄才会释放；独占 ipc_io_mu 并重试，不能一次 remove_all 失败就放弃。
      std::unique_lock iolk(ipc_io_mu);
      root_removed = removeSandboxRootWithRetry(root_to_remove, std::chrono::seconds(15), &cleanup_detail);
    }
    if (!root_removed) pending_cleanup_root = root_to_remove;
    active_backend_kind.clear();
    active_bind_host.clear();
    if (!root_removed) {
      setState(CuaSandboxState::Error, "Windows Sandbox 已停止，但临时映射目录回收失败: " + cleanup_detail);
    } else if (!processes_closed) {
      setState(CuaSandboxState::Error, "Windows Sandbox 停止超时：仍有沙盒进程未退出");
    } else {
      setState(CuaSandboxState::Stopped, "");
    }
  }
};

RemoteCuaBackend::RemoteCuaBackend() : impl_(std::make_unique<Impl>()) {}
RemoteCuaBackend::~RemoteCuaBackend() = default;

void RemoteCuaBackend::configure(const CuaConfig& cfg, const std::filesystem::path& app_bin_dir) {
  std::scoped_lock lk(impl_->mu);
  impl_->cfg = cfg;
  impl_->app_bin_dir = app_bin_dir;
}

bool RemoteCuaBackend::start(std::string_view workspace_root, std::string* err_out, std::stop_token stop) {
  std::unique_lock llk(impl_->lifecycle_mu);
  if (impl_->shut_down.load(std::memory_order_acquire)) {
    if (err_out) *err_out = "Sandbox backend is shutting down";
    return false;
  }
  std::string kind;
  std::string bind_host;
  {
    std::scoped_lock lk(impl_->mu);
    kind = impl_->cfg.sandbox_backend;
    bind_host = trimAscii(impl_->cfg.remote_bind_host);
  }
  const std::string norm_kind = (kind == "remote_agent") ? "remote_agent" : "windows_sandbox";
  const bool backend_matches = (impl_->active_backend_kind == norm_kind) &&
                               (norm_kind != "remote_agent" || impl_->active_bind_host == bind_host);
  const CuaSandboxState cur_state = impl_->state.load(std::memory_order_acquire);
  if (cur_state == CuaSandboxState::Connected && backend_matches) return true;
  if (cur_state == CuaSandboxState::WaitingForAgent && impl_->worker.joinable() && backend_matches) {
    if (norm_kind != "remote_agent") {
      // 已有沙盒正在启动中：复用当前启动代际并在锁外等待连入，不重复拉起进程
      const uint64_t cur_gen = impl_->lifecycle_gen.load(std::memory_order_acquire);
      llk.unlock();
      return impl_->waitSandboxConnected(cur_gen, err_out, stop);
    }
    if (err_out) *err_out = statusMessage();
    return false;
  }
  impl_->stopAllLocked();
  if (norm_kind == "remote_agent") return impl_->startTcpListener(err_out);
  return impl_->startWindowsSandboxLocked(llk, workspace_root, err_out, stop);
}

void RemoteCuaBackend::stop() {
  std::scoped_lock llk(impl_->lifecycle_mu);
  impl_->stopAllLocked();
}

void RemoteCuaBackend::shutdown() {
  impl_->shut_down.store(true, std::memory_order_release);
  impl_->stop_flag.store(true, std::memory_order_release);
  impl_->lifecycle_gen.fetch_add(1, std::memory_order_acq_rel);
  std::scoped_lock llk(impl_->lifecycle_mu);
  impl_->stopAllLocked();
}

void RemoteCuaBackend::regenerateToken() {
  std::scoped_lock lk(impl_->mu);
  if (!impl_->auth_token.empty()) {
    crypto::secureWipeMemory(impl_->auth_token.data(), impl_->auth_token.size());
  }
  impl_->auth_token = makeRandomToken64();
}

void RemoteCuaBackend::showNativeSandboxWindow() {
#ifdef _WIN32
  EnumWindows(
      [](HWND hwnd, LPARAM) -> BOOL {
        if (!IsWindowVisible(hwnd)) return TRUE;
        wchar_t tbuf[256]{};
        GetWindowTextW(hwnd, tbuf, 256);
        const std::wstring t(tbuf);
        if (t.find(L"Windows Sandbox") != std::wstring::npos || t.find(L"Windows 沙盒") != std::wstring::npos) {
          if (IsIconic(hwnd)) ShowWindow(hwnd, SW_RESTORE);
          SetForegroundWindow(hwnd);
          return FALSE;
        }
        return TRUE;
      },
      0);
#endif
}

CuaSandboxState RemoteCuaBackend::sandboxState() const {
  return impl_->state.load(std::memory_order_acquire);
}

std::string RemoteCuaBackend::statusMessage() const {
  std::scoped_lock lk(impl_->mu);
  return impl_->status_msg;
}

std::string RemoteCuaBackend::peerName() const {
  std::scoped_lock lk(impl_->mu);
  return impl_->peer_name;
}

std::string RemoteCuaBackend::pairCommand() const {
  std::scoped_lock lk(impl_->mu);
  const uint16_t port = impl_->listen_port > 0 ? impl_->listen_port : 19471;
  const std::string bind_host = trimAscii(impl_->cfg.remote_bind_host);
  const std::string& ip = (!bind_host.empty() && bind_host != "0.0.0.0") ? bind_host : impl_->host_ip;
  return "dsh_cua_agent.exe --connect " + ip + ":" + std::to_string(port) +
         " --token " + impl_->auth_token;
}

void RemoteCuaBackend::setStatusCallback(std::function<void()> cb) {
  std::scoped_lock lk(impl_->mu);
  impl_->on_status = std::move(cb);
}

CuaExecutionMode RemoteCuaBackend::mode() const noexcept {
  std::scoped_lock lk(impl_->mu);
  return impl_->cfg.sandbox_backend == "remote_agent" ? CuaExecutionMode::RemoteAgent
                                                      : CuaExecutionMode::WindowsSandbox;
}

CuaEnvStatus RemoteCuaBackend::queryEnvStatus() {
  std::scoped_lock lk(impl_->mu);
  return impl_->remote_env;
}

CuaBackendResponse RemoteCuaBackend::execute(const CuaBackendRequest& req, std::stop_token stop) {
  if (impl_->state.load(std::memory_order_acquire) != CuaSandboxState::Connected) {
    CuaBackendResponse r;
    r.ok = false;
    r.error_code = "SANDBOX_NOT_CONNECTED";
    r.error_message = "Isolated sandbox agent is not connected; start sandbox or connect remote agent in settings";
    r.output = r.error_code + ": " + r.error_message;
    return r;
  }

  auto prom = std::make_shared<std::promise<CuaBackendResponse>>();
  auto fut = prom->get_future();
  uint64_t req_id = 0;
  {
    std::scoped_lock lk(impl_->pending_mu);
    req_id = impl_->next_req_id++;
    impl_->pending.emplace(req_id, prom);
  }

  const nlohmann::json req_json = serializeBackendRequest(req, req_id);
  bool sent = false;
  bool used_ipc_dir = false;
  {
    std::shared_lock iolk(impl_->ipc_io_mu);
    if (!impl_->stop_flag.load(std::memory_order_acquire)) {
      if (const auto ipc_dir = impl_->currentIpcDir(); !ipc_dir.empty()) {
        used_ipc_dir = true;
        sent = writeJsonAtomic(ipc_dir / formatSeqFilename("req_", req_id, ".json"), req_json);
      }
    }
  }
  if (!used_ipc_dir && !impl_->stop_flag.load(std::memory_order_acquire)) {
#ifdef _WIN32
    if (auto ch = impl_->getActiveChannel()) {
      const std::string s = req_json.dump();
      sent = ch->sendFrame(CuaRpcFrameType::RpcReq,
                           std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(s.data()), s.size()));
    }
#endif
  }

  if (!sent) {
    impl_->deliverPending(req_id, {false, "SANDBOX_SEND_FAILED", "Failed to dispatch RPC to sandbox agent",
                                   "SANDBOX_SEND_FAILED: Failed to dispatch RPC to sandbox agent"});
  }

  const auto deadline = std::chrono::steady_clock::now() +
                        std::chrono::milliseconds(std::clamp<int64_t>(req.config.timeout_ms, 3000, 60'000));
  while (std::chrono::steady_clock::now() < deadline) {
    if (stop.stop_requested()) {
      std::scoped_lock lk(impl_->pending_mu);
      impl_->pending.erase(req_id);
      return {false, "CANCELLED", "Sandbox RPC cancelled", "CANCELLED: Sandbox RPC cancelled"};
    }
    if (fut.wait_for(std::chrono::milliseconds(30)) == std::future_status::ready) {
      auto resp = fut.get();
      // 提取远端捎带的外部窗口活动通知并剥离内部元数据字段（防御性类型检查防止恶意外端 JSON 抛异常）
      if (resp.meta && resp.meta->is_object() && resp.meta->contains("_remote_activity_notices")) {
        try {
          const auto& narr = (*resp.meta)["_remote_activity_notices"];
          if (narr.is_array() && !req.session_id.empty()) {
            std::scoped_lock nlk(impl_->notices_mu);
            auto& dst = impl_->remote_notices[req.session_id];
            for (const auto& item : narr) {
              if (!item.is_object()) continue;
              CuaWindowActivityNotice n;
              if (auto it = item.find("app_handle"); it != item.end() && it->is_string()) {
                n.app_handle = it->get<std::string>();
              }
              if (auto it = item.find("window_id"); it != item.end() && it->is_string()) {
                n.window_id = it->get<std::string>();
              }
              if (auto it = item.find("source"); it != item.end() && it->is_string()) {
                n.source = it->get<std::string>();
              }
              if (!n.window_id.empty()) dst.push_back(std::move(n));
            }
          }
        } catch (...) {
        }
        resp.meta->erase("_remote_activity_notices");
        if (resp.meta->empty()) resp.meta.reset();
      }
      return resp;
    }
    if (impl_->stop_flag.load(std::memory_order_acquire) ||
        impl_->state.load(std::memory_order_acquire) != CuaSandboxState::Connected) {
      std::scoped_lock lk(impl_->pending_mu);
      impl_->pending.erase(req_id);
      return {false, "CANCELLED", "Sandbox backend stopped", "CANCELLED: Sandbox backend stopped"};
    }
  }
  {
    std::scoped_lock lk(impl_->pending_mu);
    impl_->pending.erase(req_id);
  }
  return {false, "SANDBOX_TIMEOUT", "Timed out waiting for sandbox agent response",
          "SANDBOX_TIMEOUT: Timed out waiting for sandbox agent response"};
}

void RemoteCuaBackend::clearSession(std::string_view session_id) {
  {
    std::scoped_lock nlk(impl_->notices_mu);
    if (session_id.empty()) impl_->remote_notices.clear();
    else impl_->remote_notices.erase(std::string(session_id));
  }
  if (impl_->state.load(std::memory_order_acquire) != CuaSandboxState::Connected) return;
  CuaBackendRequest req;
  req.session_id = std::string(session_id);
  req.action = "_clear_session";
  req.config.timeout_ms = 3000;
  std::stop_source ss;
  (void)execute(req, ss.get_token());
}

void RemoteCuaBackend::releaseAllInputs() {
  clearSession("");
}

std::vector<CuaWindowActivityNotice> RemoteCuaBackend::takeWindowActivityNotices(std::string_view session_id) {
  std::vector<CuaWindowActivityNotice> out;
  if (session_id.empty()) return out;
  std::scoped_lock nlk(impl_->notices_mu);
  auto it = impl_->remote_notices.find(std::string(session_id));
  if (it != impl_->remote_notices.end()) {
    out = std::move(it->second);
    impl_->remote_notices.erase(it);
  }
  return out;
}

void RemoteCuaBackend::setPreviewCallback(std::function<void(CuaPreviewFrame)> cb) {
  std::scoped_lock lk(impl_->mu);
  impl_->on_preview = std::move(cb);
}

void RemoteCuaBackend::setPreviewStreaming(bool enabled, int fps) {
  impl_->preview_wanted.store(enabled, std::memory_order_release);
  impl_->preview_fps.store(std::clamp(fps, 1, 15), std::memory_order_release);
  impl_->syncStreamCtrl();
}

bool RemoteCuaBackend::sendTakeoverEvent(const CuaTakeoverEvent& ev) {
  if (impl_->stop_flag.load(std::memory_order_acquire) ||
      impl_->state.load(std::memory_order_acquire) != CuaSandboxState::Connected) {
    return false;
  }
  const nlohmann::json j = serializeTakeoverEvent(ev);
  {
    std::shared_lock iolk(impl_->ipc_io_mu);
    if (impl_->stop_flag.load(std::memory_order_acquire)) return false;
    if (const auto ipc_dir = impl_->currentIpcDir(); !ipc_dir.empty()) {
      const uint64_t seq = impl_->takeover_seq.fetch_add(1, std::memory_order_relaxed);
      return writeJsonAtomic(ipc_dir / formatSeqFilename("tk_", seq, ".json"), j);
    }
  }
#ifdef _WIN32
  if (auto ch = impl_->getActiveChannel()) {
    const std::string s = j.dump();
    return ch->sendFrame(CuaRpcFrameType::TakeoverInput,
                         std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(s.data()), s.size()));
  }
  return false;
#else
  return false;
#endif
}

}  // namespace dsh::plugin::cua
