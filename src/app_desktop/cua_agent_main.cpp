#include "plugin/desktop/cua/cua_backend.h"
#include "plugin/desktop/cua/cua_rpc_proto.h"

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
#include <filesystem>
#include <iostream>
#include <mutex>
#include <stop_token>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace {

using namespace dsh::plugin;
using namespace dsh::plugin::cua;

std::string localComputerName() {
#ifdef _WIN32
  wchar_t buf[256]{};
  DWORD n = static_cast<DWORD>(std::size(buf));
  if (GetComputerNameW(buf, &n) && n > 0) return dsh::utf::wideToUtf8(std::wstring_view(buf, n));
#endif
  return "WindowsAgent";
}

// 模式 A：Windows Sandbox 零端口映射目录循环（--ipc-dir <path>）
int runMappedFolderAgent(const std::filesystem::path& ipc_dir) {
  std::error_code ec;
  std::filesystem::create_directories(ipc_dir, ec);

  LocalCuaBackend backend;
  const auto env = backend.queryEnvStatus();
  (void)writeJsonAtomic(ipc_dir / "agent_ready.json",
                        {{"host_name", localComputerName()}, {"version", DSH_APP_VERSION}, {"env", serializeEnvStatus(env)}});

  std::atomic<bool> stopping{false};
  std::atomic<bool> stream_enabled{false};
  std::atomic<int> stream_fps{8};
  std::atomic<int> stream_max_w{960};
  std::atomic<int> stream_q{72};
  std::filesystem::file_time_type last_ctrl_time = std::filesystem::file_time_type::min();

  // 独立预览帧推送线程：仅当宿主机悬浮窗可见（stream_enabled）时工作，静止画面按哈希跳过编码
  std::thread preview_thread([&]() {
    uint64_t last_hash = 0;
    while (!stopping.load(std::memory_order_acquire)) {
      if (stream_enabled.load(std::memory_order_acquire)) {
        CuaPreviewFrame frame;
        if (backend.captureDesktopPreviewJpeg(stream_max_w.load(), stream_q.load(), frame, last_hash)) {
          (void)writeFileAtomic(ipc_dir / "preview.jpg", frame.jpeg_bytes);
        }
        const int fps = std::clamp(stream_fps.load(), 1, 15);
        std::this_thread::sleep_for(std::chrono::milliseconds(1000 / fps));
      } else {
        last_hash = 0;
        std::this_thread::sleep_for(std::chrono::milliseconds(120));
      }
    }
  });

  auto last_hb = std::chrono::steady_clock::now() - std::chrono::seconds(10);
  std::stop_source stop_src;

  while (!stopping.load(std::memory_order_acquire)) {
    if (std::filesystem::is_regular_file(ipc_dir / "shutdown.flag", ec)) {
      stopping.store(true, std::memory_order_release);
      break;
    }

    // 1) 更新心跳文件（每 3 秒一次）
    const auto now = std::chrono::steady_clock::now();
    if (now - last_hb >= std::chrono::seconds(3)) {
      last_hb = now;
      (void)writeJsonAtomic(ipc_dir / "heartbeat.ts", {{"ok", true}});
    }

    // 2) 检查预览流控制文件 stream_ctrl.json
    const auto ctrl_path = ipc_dir / "stream_ctrl.json";
    if (std::filesystem::is_regular_file(ctrl_path, ec)) {
      const auto wt = std::filesystem::last_write_time(ctrl_path, ec);
      if (!ec && wt != last_ctrl_time) {
        std::vector<uint8_t> raw;
        if (readFileBytes(ctrl_path, raw)) {
          last_ctrl_time = wt;
          try {
            const auto cj = nlohmann::json::parse(raw.begin(), raw.end());
            stream_enabled.store(cj.value("enable", false), std::memory_order_release);
            stream_fps.store(std::clamp(cj.value("fps", 8), 1, 15), std::memory_order_release);
            stream_max_w.store(std::clamp(cj.value("max_width", 960), 320, 1280), std::memory_order_release);
            stream_q.store(std::clamp(cj.value("jpeg_quality", 72), 40, 90), std::memory_order_release);
          } catch (...) {}
        }
      }
    }

    // 3) 优先处理人工接管输入 tk_*.json，再处理 RPC 请求 req_*.json
    bool did_work = false;
    for (const auto& entry : std::filesystem::directory_iterator(ipc_dir, ec)) {
      if (!entry.is_regular_file(ec)) continue;
      const std::string fn = entry.path().filename().string();
      if (fn.starts_with("tk_") && fn.ends_with(".json")) {
        std::vector<uint8_t> raw;
        if (readFileBytes(entry.path(), raw)) {
          std::filesystem::remove(entry.path(), ec);
          try {
            CuaTakeoverEvent ev;
            if (deserializeTakeoverEvent(nlohmann::json::parse(raw.begin(), raw.end()), ev)) {
              (void)backend.sendTakeoverEvent(ev);
              did_work = true;
            }
          } catch (...) {}
        }
      } else if (fn.starts_with("req_") && fn.ends_with(".json")) {
        std::vector<uint8_t> raw;
        if (readFileBytes(entry.path(), raw)) {
          std::filesystem::remove(entry.path(), ec);
          try {
            CuaBackendRequest req;
            uint64_t req_id = 0;
            if (deserializeBackendRequest(nlohmann::json::parse(raw.begin(), raw.end()), req, req_id)) {
              req.dsh_home = ipc_dir;
              const auto resp = backend.execute(req, stop_src.get_token());
              const auto packed = serializeBackendResponse(req_id, resp);
              (void)writeFileAtomic(ipc_dir / ("resp_" + std::to_string(req_id) + ".bin"), packed);
              did_work = true;
            }
          } catch (...) {}
        }
      }
    }

    if (!did_work) std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }

  stop_src.request_stop();
  backend.releaseAllInputs();
  backend.shutdownOverlays();
  if (preview_thread.joinable()) preview_thread.join();
  return 0;
}

// 模式 B：反向 TCP + 256-bit Token 代理循环（--connect <host:port> --token <hex>）
int runTcpRemoteAgent(const std::string& host_port, const std::string& token) {
#ifdef _WIN32
  if (!ensureWinsockInit()) return 2;
  const size_t colon = host_port.rfind(':');
  if (colon == std::string::npos || colon == 0 || colon + 1 >= host_port.size()) {
    std::cerr << "Invalid --connect address (expected host:port)\n";
    return 2;
  }
  const std::string host = host_port.substr(0, colon);
  const std::string port = host_port.substr(colon + 1);

  addrinfo hints{};
  hints.ai_family = AF_INET;
  hints.ai_socktype = SOCK_STREAM;
  addrinfo* res = nullptr;
  if (getaddrinfo(host.c_str(), port.c_str(), &hints, &res) != 0 || !res) {
    std::cerr << "Failed to resolve host: " << host << "\n";
    return 3;
  }
  SOCKET s = socket(res->ai_family, res->ai_socktype, res->ai_protocol);
  if (s == INVALID_SOCKET || connect(s, res->ai_addr, static_cast<int>(res->ai_addrlen)) != 0) {
    if (s != INVALID_SOCKET) closesocket(s);
    freeaddrinfo(res);
    std::cerr << "Failed to connect to " << host_port << "\n";
    return 4;
  }
  freeaddrinfo(res);

  LocalCuaBackend backend;
  const auto env = backend.queryEnvStatus();
  const std::string auth_str =
      nlohmann::json{{"token", token}, {"host_name", localComputerName()}, {"env", serializeEnvStatus(env)}}.dump();
  if (!sendSocketFrame(static_cast<uintptr_t>(s), CuaRpcFrameType::Auth,
                       std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(auth_str.data()), auth_str.size()))) {
    closesocket(s);
    return 5;
  }
  CuaRpcFrame ack;
  if (!recvSocketFrame(static_cast<uintptr_t>(s), ack, 5000) || ack.type != CuaRpcFrameType::AuthOk) {
    std::cerr << "Authentication rejected by host\n";
    closesocket(s);
    return 6;
  }
  std::cout << "Connected to DSH-N host " << host_port << " as " << localComputerName() << "\n";

  std::mutex send_mu;
  std::atomic<bool> stopping{false};
  std::atomic<bool> stream_enabled{false};
  std::atomic<int> stream_fps{8};
  std::atomic<int> stream_max_w{960};
  std::atomic<int> stream_q{72};

  std::thread preview_thread([&]() {
    uint64_t last_hash = 0;
    while (!stopping.load(std::memory_order_acquire)) {
      if (stream_enabled.load(std::memory_order_acquire)) {
        CuaPreviewFrame frame;
        if (backend.captureDesktopPreviewJpeg(stream_max_w.load(), stream_q.load(), frame, last_hash)) {
          const auto packed = packJsonAndBlob(
              {{"width", frame.width}, {"height", frame.height}, {"title", localComputerName()}}, frame.jpeg_bytes);
          std::scoped_lock lk(send_mu);
          if (!sendSocketFrame(static_cast<uintptr_t>(s), CuaRpcFrameType::PreviewFrame, packed)) {
            stopping.store(true, std::memory_order_release);
            break;
          }
        }
        const int fps = std::clamp(stream_fps.load(), 1, 15);
        std::this_thread::sleep_for(std::chrono::milliseconds(1000 / fps));
      } else {
        last_hash = 0;
        std::this_thread::sleep_for(std::chrono::milliseconds(120));
      }
    }
  });

  std::stop_source stop_src;
  const std::filesystem::path tmp_home = std::filesystem::temp_directory_path() / "dsh_cua_remote_cache";
  while (!stopping.load(std::memory_order_acquire)) {
    CuaRpcFrame fr;
    if (!recvSocketFrame(static_cast<uintptr_t>(s), fr, 15'000)) {
      break;
    }
    if (fr.type == CuaRpcFrameType::Shutdown) {
      break;
    } else if (fr.type == CuaRpcFrameType::Ping) {
      std::scoped_lock lk(send_mu);
      (void)sendSocketFrame(static_cast<uintptr_t>(s), CuaRpcFrameType::Pong, {});
    } else if (fr.type == CuaRpcFrameType::StreamCtrl) {
      try {
        const auto cj = nlohmann::json::parse(fr.payload.begin(), fr.payload.end());
        stream_enabled.store(cj.value("enable", false), std::memory_order_release);
        stream_fps.store(std::clamp(cj.value("fps", 8), 1, 15), std::memory_order_release);
        stream_max_w.store(std::clamp(cj.value("max_width", 960), 320, 1280), std::memory_order_release);
        stream_q.store(std::clamp(cj.value("jpeg_quality", 72), 40, 90), std::memory_order_release);
      } catch (...) {}
    } else if (fr.type == CuaRpcFrameType::TakeoverInput) {
      try {
        CuaTakeoverEvent ev;
        if (deserializeTakeoverEvent(nlohmann::json::parse(fr.payload.begin(), fr.payload.end()), ev)) {
          (void)backend.sendTakeoverEvent(ev);
        }
      } catch (...) {}
    } else if (fr.type == CuaRpcFrameType::RpcReq) {
      try {
        CuaBackendRequest req;
        uint64_t req_id = 0;
        if (deserializeBackendRequest(nlohmann::json::parse(fr.payload.begin(), fr.payload.end()), req, req_id)) {
          req.dsh_home = tmp_home;
          const auto resp = backend.execute(req, stop_src.get_token());
          const auto packed = serializeBackendResponse(req_id, resp);
          std::scoped_lock lk(send_mu);
          if (!sendSocketFrame(static_cast<uintptr_t>(s), CuaRpcFrameType::RpcResp, packed)) break;
        }
      } catch (...) {}
    }
  }

  stopping.store(true, std::memory_order_release);
  stop_src.request_stop();
  closesocket(s);
  backend.releaseAllInputs();
  backend.shutdownOverlays();
  if (preview_thread.joinable()) preview_thread.join();
  return 0;
#else
  (void)host_port;
  (void)token;
  return 1;
#endif
}

}  // namespace

int main(int argc, char** argv) {
#ifdef _WIN32
  SetConsoleOutputCP(CP_UTF8);
  SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
#endif
  std::filesystem::path ipc_dir;
  std::string connect_addr;
  std::string token;
  for (int i = 1; i < argc; ++i) {
    const std::string_view a = argv[i];
    if (a == "--version" || a == "-v") {
      std::cout << "dsh_cua_agent " DSH_APP_VERSION "\n";
      return 0;
    }
    if (a == "--ipc-dir" && i + 1 < argc) ipc_dir = dsh::utf::utf8ToWide(argv[++i]);
    else if (a == "--connect" && i + 1 < argc) connect_addr = argv[++i];
    else if (a == "--token" && i + 1 < argc) token = argv[++i];
  }

  if (!ipc_dir.empty()) return runMappedFolderAgent(ipc_dir);
  if (!connect_addr.empty() && !token.empty()) return runTcpRemoteAgent(connect_addr, token);

  std::cout << "DSH-N Computer Use Isolated Agent\n"
            << "Usage:\n"
            << "  dsh_cua_agent --ipc-dir <mapped_ipc_dir>\n"
            << "  dsh_cua_agent --connect <host:port> --token <64hex_token>\n";
  return 1;
}
