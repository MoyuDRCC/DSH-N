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
#endif

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <fstream>
#include <future>
#include <mutex>
#include <sstream>
#include <thread>
#include <unordered_map>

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

std::string makeRandomToken64() {
  std::string t = crypto::randomUuidV4() + crypto::randomUuidV4();
  t.erase(std::remove(t.begin(), t.end(), '-'), t.end());
  return t;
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

  // 预览流开关状态
  std::atomic<bool> preview_wanted{false};
  std::atomic<int> preview_fps{8};
  uint64_t preview_seq = 1;
  std::atomic<uint64_t> takeover_seq{1};

  // 3A Windows Sandbox 映射目录通道状态
  std::filesystem::path sbx_root;
  std::filesystem::path sbx_ipc_dir;
  std::filesystem::path sbx_wsb_path;
  uint32_t sbx_pid = 0;

  // 3B 远程/VM 反向 TCP 监听通道状态
  std::string auth_token;
  uint16_t listen_port = 0;
  std::string host_ip;
  std::mutex sock_mu;
  uintptr_t listen_sock = ~uintptr_t{0};
  uintptr_t client_sock = ~uintptr_t{0};

  // 后台驱动线程
  std::atomic<bool> stop_flag{false};
  std::thread worker;

  Impl() {
    auth_token = makeRandomToken64();
    host_ip = detectPreferredHostIpv4();
  }

  ~Impl() { stopAll(); }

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

  void syncStreamCtrl() {
    const nlohmann::json ctrl = {{"enable", preview_wanted.load(std::memory_order_acquire)},
                                 {"fps", preview_fps.load(std::memory_order_acquire)},
                                 {"max_width", 960},
                                 {"jpeg_quality", 72}};
    if (!sbx_ipc_dir.empty()) {
      (void)writeJsonAtomic(sbx_ipc_dir / "stream_ctrl.json", ctrl);
      return;
    }
#ifdef _WIN32
    std::scoped_lock lk(sock_mu);
    if (client_sock != static_cast<uintptr_t>(INVALID_SOCKET)) {
      const std::string s = ctrl.dump();
      (void)sendSocketFrame(client_sock, CuaRpcFrameType::StreamCtrl,
                            std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(s.data()), s.size()));
    }
#endif
  }

  // ---- 3A: Windows Sandbox 映射目录零端口通道 ----
  bool startWindowsSandbox(std::string_view workspace_root, std::string* err_out, std::stop_token stop = {}) {
#ifdef _WIN32
    if (!isWindowsSandboxInstalled()) {
      const std::string msg =
          "Windows Sandbox 未启用。请以管理员运行: Enable-WindowsOptionalFeature -Online -FeatureName Containers-DisposableClientVM -All";
      setState(CuaSandboxState::Error, msg);
      if (err_out) *err_out = msg;
      return false;
    }
    const std::filesystem::path agent_exe = app_bin_dir / "dsh_cua_agent.exe";
    std::error_code ec;
    if (!std::filesystem::is_regular_file(agent_exe, ec)) {
      const std::string msg = "未找到隔离代理可执行文件: " + agent_exe.string();
      setState(CuaSandboxState::Error, msg);
      if (err_out) *err_out = msg;
      return false;
    }

    sbx_root = std::filesystem::temp_directory_path(ec) / ("dsh_cua_sbx_" + crypto::randomUuidV4().substr(0, 8));
    sbx_ipc_dir = sbx_root / "ipc";
    sbx_wsb_path = sbx_root / "dsh_cua.wsb";
    std::filesystem::create_directories(sbx_ipc_dir, ec);

    const std::string mount_mode = [&]() {
      std::scoped_lock lk(mu);
      return cfg.sandbox_workspace_mount;
    }();

    std::ostringstream wsb;
    wsb << "<Configuration>\n"
        << "  <VGpu>Enable</VGpu>\n"
        << "  <Networking>Enable</Networking>\n"
        << "  <AudioInput>Disable</AudioInput>\n"
        << "  <VideoInput>Disable</VideoInput>\n"
        << "  <ProtectedClient>Disable</ProtectedClient>\n"
        << "  <MappedFolders>\n"
        << "    <MappedFolder>\n"
        << "      <HostFolder>" << xmlEscape(utf::wideToUtf8(app_bin_dir.wstring())) << "</HostFolder>\n"
        << "      <SandboxFolder>C:\\DSH-CUA\\bin</SandboxFolder>\n"
        << "      <ReadOnly>true</ReadOnly>\n"
        << "    </MappedFolder>\n"
        << "    <MappedFolder>\n"
        << "      <HostFolder>" << xmlEscape(utf::wideToUtf8(sbx_ipc_dir.wstring())) << "</HostFolder>\n"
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
      std::ofstream ofs(sbx_wsb_path, std::ios::binary | std::ios::trunc);
      ofs << wsb.str();
    }

    wchar_t sys_dir[MAX_PATH]{};
    GetSystemDirectoryW(sys_dir, MAX_PATH);
    std::wstring cmd = L"\"" + (std::filesystem::path(sys_dir) / L"WindowsSandbox.exe").wstring() + L"\" \"" +
                       sbx_wsb_path.wstring() + L"\"";
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_SHOWNOACTIVATE;
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi)) {
      const std::string msg = "启动 WindowsSandbox.exe 失败 (err=" + std::to_string(GetLastError()) + ")";
      setState(CuaSandboxState::Error, msg);
      if (err_out) *err_out = msg;
      return false;
    }
    sbx_pid = pi.dwProcessId;
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);

    stop_flag.store(false, std::memory_order_release);
    setState(CuaSandboxState::WaitingForAgent, "正在启动 Windows Sandbox，等待隔离代理就绪...");
    worker = std::thread([this]() { runMappedFolderLoop(); });

    // 等待最多 25 秒让沙盒首次启动并回写 agent_ready.json（支持 stop_token 立即取消）
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(25);
    while (std::chrono::steady_clock::now() < deadline && !stop_flag.load(std::memory_order_acquire)) {
      if (stop.stop_requested()) {
        if (err_out) *err_out = "Windows Sandbox 启动已取消";
        return false;
      }
      if (state.load(std::memory_order_acquire) == CuaSandboxState::Connected) return true;
      std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    if (state.load(std::memory_order_acquire) == CuaSandboxState::Connected) return true;
    const std::string msg = "Windows Sandbox 启动超时（仍可在后台继续等待其连入）";
    if (err_out) *err_out = msg;
    return false;
#else
    (void)workspace_root;
    if (err_out) *err_out = "Windows Sandbox is only supported on Windows";
    return false;
#endif
  }

  void runMappedFolderLoop() {
    auto last_preview_write = std::filesystem::file_time_type::min();
    auto last_hb_seen = std::chrono::steady_clock::now();
    std::error_code ec;

    while (!stop_flag.load(std::memory_order_acquire)) {
      // 1) 检查就绪握手文件 agent_ready.json
      const auto ready_file = sbx_ipc_dir / "agent_ready.json";
      if (state.load(std::memory_order_acquire) != CuaSandboxState::Connected &&
          std::filesystem::is_regular_file(ready_file, ec)) {
        std::vector<uint8_t> raw;
        if (readFileBytes(ready_file, raw) && !raw.empty()) {
          try {
            const auto j = nlohmann::json::parse(raw.begin(), raw.end());
            {
              std::scoped_lock lk(mu);
              peer_name = j.value("host_name", std::string{"WindowsSandbox"});
              if (j.contains("env")) remote_env = deserializeEnvStatus(j["env"]);
            }
            last_hb_seen = std::chrono::steady_clock::now();
            setState(CuaSandboxState::Connected, "已连接 Windows Sandbox");
            syncStreamCtrl();
          } catch (...) {}
        }
      }

      // 2) 扫描已完成的 RPC 响应文件 resp_<id>.bin
      for (const auto& entry : std::filesystem::directory_iterator(sbx_ipc_dir, ec)) {
        if (!entry.is_regular_file(ec)) continue;
        const std::string fn = entry.path().filename().string();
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
        const auto pf = sbx_ipc_dir / "preview.jpg";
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
        const auto hb = sbx_ipc_dir / "heartbeat.ts";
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

      std::this_thread::sleep_for(std::chrono::milliseconds(12));
    }
  }

  // ---- 3B: 远程 / Hyper-V VM 反向 TCP + 256-bit Token 通道 ----
  bool startTcpListener(std::string* err_out) {
#ifdef _WIN32
    if (!ensureWinsockInit()) {
      if (err_out) *err_out = "WSAStartup failed";
      return false;
    }
    SOCKET ls = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (ls == INVALID_SOCKET) {
      if (err_out) *err_out = "Failed to create TCP listener socket";
      return false;
    }
    int opt = 1;
    setsockopt(ls, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&opt), sizeof(opt));
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = INADDR_ANY;
    addr.sin_port = htons(19471);
    if (bind(ls, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
      addr.sin_port = 0;  // 端口被占用时回退系统随机高端口
      if (bind(ls, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
        closesocket(ls);
        if (err_out) *err_out = "Failed to bind TCP listener";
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
      host_ip = detectPreferredHostIpv4();
    }
    {
      std::scoped_lock lk(sock_mu);
      listen_sock = static_cast<uintptr_t>(ls);
      client_sock = static_cast<uintptr_t>(INVALID_SOCKET);
    }

    stop_flag.store(false, std::memory_order_release);
    setState(CuaSandboxState::WaitingForAgent, "等待远程/VM 中的 dsh_cua_agent.exe 连入...");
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

      // 3 秒内必须完成 256-bit Token 首包鉴权，未通过立即断连
      CuaRpcFrame auth_frame;
      bool authed = false;
      if (recvSocketFrame(static_cast<uintptr_t>(cs), auth_frame, 3000) &&
          auth_frame.type == CuaRpcFrameType::Auth) {
        try {
          const auto j = nlohmann::json::parse(auth_frame.payload.begin(), auth_frame.payload.end());
          std::string expected_tok;
          {
            std::scoped_lock lk(mu);
            expected_tok = auth_token;
          }
          if (constantTimeEquals(j.value("token", std::string{}), expected_tok)) {
            authed = true;
            {
              std::scoped_lock lk(mu);
              peer_name = j.value("host_name", std::string{"RemoteWindows"});
              if (j.contains("env")) remote_env = deserializeEnvStatus(j["env"]);
            }
          }
        } catch (...) {}
      }
      if (!authed) {
        closesocket(cs);
        continue;
      }

      const std::string ok_str = nlohmann::json{{"ok", true}}.dump();
      if (!sendSocketFrame(static_cast<uintptr_t>(cs), CuaRpcFrameType::AuthOk,
                           std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(ok_str.data()), ok_str.size()))) {
        closesocket(cs);
        continue;
      }

      {
        std::scoped_lock lk(sock_mu);
        client_sock = static_cast<uintptr_t>(cs);
      }
      setState(CuaSandboxState::Connected, "已连接远程代理 · " + peer_name);
      syncStreamCtrl();

      // 接收循环（支持 RPC 响应、JPEG 预览流与心跳保活）
      auto last_ping = std::chrono::steady_clock::now();
      while (!stop_flag.load(std::memory_order_acquire)) {
        CuaRpcFrame fr;
        if (recvSocketFrame(static_cast<uintptr_t>(cs), fr, 1000)) {
          if (fr.type == CuaRpcFrameType::RpcResp) {
            uint64_t rid = 0;
            CuaBackendResponse resp;
            if (deserializeBackendResponse(fr.payload, rid, resp)) {
              deliverPending(rid, std::move(resp));
            }
          } else if (fr.type == CuaRpcFrameType::PreviewFrame) {
            nlohmann::json pj;
            std::vector<uint8_t> jpg;
            if (unpackJsonAndBlob(fr.payload, pj, jpg)) {
              pushPreviewFrame(pj.value("width", 0), pj.value("height", 0), std::move(jpg),
                               pj.value("title", peer_name));
            }
          } else if (fr.type == CuaRpcFrameType::Ping) {
            std::scoped_lock lk(sock_mu);
            (void)sendSocketFrame(client_sock, CuaRpcFrameType::Pong, {});
          }
          continue;
        }
        // select 超时：每 5 秒发一次 Ping 检测断线
        const auto now = std::chrono::steady_clock::now();
        if (now - last_ping >= std::chrono::seconds(5)) {
          last_ping = now;
          std::scoped_lock lk(sock_mu);
          if (!sendSocketFrame(client_sock, CuaRpcFrameType::Ping, {})) break;
        }
      }

      {
        std::scoped_lock lk(sock_mu);
        if (client_sock != static_cast<uintptr_t>(INVALID_SOCKET)) {
          closesocket(static_cast<SOCKET>(client_sock));
          client_sock = static_cast<uintptr_t>(INVALID_SOCKET);
        }
      }
      failAllPending("SANDBOX_DISCONNECTED", "Remote CUA agent disconnected");
      if (!stop_flag.load(std::memory_order_acquire)) {
        setState(CuaSandboxState::WaitingForAgent, "远程代理已断开，等待重新连入...");
      }
    }
#endif
  }

  void stopAll() {
    stop_flag.store(true, std::memory_order_release);
    if (!sbx_ipc_dir.empty()) {
      (void)writeJsonAtomic(sbx_ipc_dir / "shutdown.flag", {{"shutdown", true}});
    }
#ifdef _WIN32
    {
      std::scoped_lock lk(sock_mu);
      if (client_sock != static_cast<uintptr_t>(INVALID_SOCKET)) {
        (void)sendSocketFrame(client_sock, CuaRpcFrameType::Shutdown, {});
        closesocket(static_cast<SOCKET>(client_sock));
        client_sock = static_cast<uintptr_t>(INVALID_SOCKET);
      }
      if (listen_sock != static_cast<uintptr_t>(INVALID_SOCKET)) {
        closesocket(static_cast<SOCKET>(listen_sock));
        listen_sock = static_cast<uintptr_t>(INVALID_SOCKET);
      }
    }
#endif
    if (worker.joinable()) worker.join();
    failAllPending("CANCELLED", "Sandbox backend stopped");

#ifdef _WIN32
    if (sbx_pid != 0) {
      if (HANDLE hp = OpenProcess(PROCESS_TERMINATE, FALSE, sbx_pid)) {
        TerminateProcess(hp, 0);
        CloseHandle(hp);
      }
      sbx_pid = 0;
    }
#endif
    if (!sbx_root.empty()) {
      std::error_code ec;
      std::filesystem::remove_all(sbx_root, ec);
      sbx_root.clear();
      sbx_ipc_dir.clear();
      sbx_wsb_path.clear();
    }
    {
      std::scoped_lock lk(mu);
      peer_name.clear();
      listen_port = 0;
    }
    setState(CuaSandboxState::Stopped, "");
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
  if (impl_->state.load(std::memory_order_acquire) == CuaSandboxState::Connected) return true;
  if (impl_->state.load(std::memory_order_acquire) == CuaSandboxState::WaitingForAgent &&
      impl_->worker.joinable()) {
    if (err_out) *err_out = impl_->status_msg;
    return false;
  }
  impl_->stopAll();
  const std::string kind = [&]() {
    std::scoped_lock lk(impl_->mu);
    return impl_->cfg.sandbox_backend;
  }();
  if (kind == "remote_agent") return impl_->startTcpListener(err_out);
  return impl_->startWindowsSandbox(workspace_root, err_out, stop);
}

void RemoteCuaBackend::stop() { impl_->stopAll(); }

void RemoteCuaBackend::regenerateToken() {
  std::scoped_lock lk(impl_->mu);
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
  return "dsh_cua_agent.exe --connect " + impl_->host_ip + ":" + std::to_string(port) +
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
  if (!impl_->sbx_ipc_dir.empty()) {
    sent = writeJsonAtomic(impl_->sbx_ipc_dir / ("req_" + std::to_string(req_id) + ".json"), req_json);
  } else {
#ifdef _WIN32
    std::scoped_lock lk(impl_->sock_mu);
    const std::string s = req_json.dump();
    sent = sendSocketFrame(impl_->client_sock, CuaRpcFrameType::RpcReq,
                           std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(s.data()), s.size()));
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
      return fut.get();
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
  if (impl_->state.load(std::memory_order_acquire) != CuaSandboxState::Connected) return;
  CuaBackendRequest req;
  req.session_id = std::string(session_id);
  req.action = "release_held_inputs";
  req.config.timeout_ms = 3000;
  std::stop_source ss;
  (void)execute(req, ss.get_token());
}

void RemoteCuaBackend::releaseAllInputs() {
  clearSession("");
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
  if (impl_->state.load(std::memory_order_acquire) != CuaSandboxState::Connected) return false;
  const nlohmann::json j = serializeTakeoverEvent(ev);
  if (!impl_->sbx_ipc_dir.empty()) {
    const uint64_t seq = impl_->takeover_seq.fetch_add(1, std::memory_order_relaxed);
    return writeJsonAtomic(impl_->sbx_ipc_dir / ("tk_" + std::to_string(seq) + ".json"), j);
  }
#ifdef _WIN32
  std::scoped_lock lk(impl_->sock_mu);
  const std::string s = j.dump();
  return sendSocketFrame(impl_->client_sock, CuaRpcFrameType::TakeoverInput,
                         std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(s.data()), s.size()));
#else
  return false;
#endif
}

}  // namespace dsh::plugin::cua
