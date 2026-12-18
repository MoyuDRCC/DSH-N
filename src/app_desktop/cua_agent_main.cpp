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
#  include <shellapi.h>
#endif

#include <algorithm>
#include <atomic>
#include <charconv>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <deque>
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

uint64_t parseSeqFromFilename(std::string_view fn, std::string_view prefix, std::string_view suffix) noexcept {
  if (fn.size() <= prefix.size() + suffix.size()) return UINT64_MAX;
  const std::string_view mid = fn.substr(prefix.size(), fn.size() - prefix.size() - suffix.size());
  uint64_t val = UINT64_MAX;
  const auto [ptr, ec] = std::from_chars(mid.data(), mid.data() + mid.size(), val);
  if (ec != std::errc{} || ptr != mid.data() + mid.size()) return UINT64_MAX;
  return val;
}

// 模式 A：Windows Sandbox 零端口映射目录循环（--ipc-dir <path>）
int runMappedFolderAgent(const std::filesystem::path& ipc_dir) {
  std::error_code ec;
  std::filesystem::create_directories(ipc_dir, ec);

  LocalCuaBackend backend;
  // Windows Sandbox LogonCommand 启动瞬间可能仍在 Winlogon→Default 桌面切换期，短暂等待桌面就绪避免误报“已锁屏”
  auto env = backend.queryEnvStatus();
  for (int i = 0; i < 15 && !env.desktop_interactive; ++i) {
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    env = backend.queryEnvStatus();
  }
  (void)writeJsonAtomic(ipc_dir / "agent_ready.json",
                        {{"host_name", localComputerName()}, {"version", DSH_APP_VERSION}, {"env", serializeEnvStatus(env)}});

  std::atomic<bool> stopping{false};
  std::atomic<bool> stream_enabled{false};
  std::atomic<int> stream_fps{8};
  std::atomic<int> stream_max_w{960};
  std::atomic<int> stream_q{72};
  std::filesystem::file_time_type last_ctrl_time = std::filesystem::file_time_type::min();

  // 独立 RPC 执行工作线程：隔离耗时操作，避免阻塞心跳、关闭信号与人工接管输入轮询
  struct PendingRpc {
    uint64_t req_id = 0;
    CuaBackendRequest req;
  };
  std::mutex rpc_mu;
  std::condition_variable rpc_cv;
  std::deque<PendingRpc> rpc_queue;
  auto requestStopAll = [&]() {
    {
      std::scoped_lock lk(rpc_mu);
      stopping.store(true, std::memory_order_release);
    }
    rpc_cv.notify_all();
  };

  // 独立预览帧推送线程：仅当宿主机悬浮窗可见（stream_enabled）时工作，静止画面按哈希跳过编码
  std::thread preview_thread([&]() {
    uint64_t last_hash = 0;
    while (!stopping.load(std::memory_order_acquire)) {
      if (stream_enabled.load(std::memory_order_acquire)) {
        try {
          CuaPreviewFrame frame;
          if (backend.captureDesktopPreviewJpeg(stream_max_w.load(), stream_q.load(), frame, last_hash)) {
            (void)writeFileAtomic(ipc_dir / "preview.jpg", frame.jpeg_bytes);
          }
        } catch (...) {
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
  std::thread rpc_worker([&]() {
    for (;;) {
      PendingRpc job;
      {
        std::unique_lock lk(rpc_mu);
        rpc_cv.wait(lk, [&]() { return stopping.load(std::memory_order_acquire) || !rpc_queue.empty(); });
        if (stopping.load(std::memory_order_acquire) && rpc_queue.empty()) break;
        job = std::move(rpc_queue.front());
        rpc_queue.pop_front();
      }
      if (stopping.load(std::memory_order_acquire)) break;
      try {
        const auto resp = backend.execute(job.req, stop_src.get_token());
        const auto packed = serializeBackendResponse(job.req_id, resp);
        (void)writeFileAtomic(ipc_dir / ("resp_" + std::to_string(job.req_id) + ".bin"), packed);
      } catch (...) {
        CuaBackendResponse err_resp;
        err_resp.ok = false;
        err_resp.error_code = "REMOTE_EXEC_ERROR";
        err_resp.error_message = "Unexpected exception while executing sandbox CUA request";
        err_resp.output = err_resp.error_code + ": " + err_resp.error_message;
        try {
          const auto packed = serializeBackendResponse(job.req_id, err_resp);
          (void)writeFileAtomic(ipc_dir / ("resp_" + std::to_string(job.req_id) + ".bin"), packed);
        } catch (...) {
        }
      }
    }
  });

  auto last_hb = std::chrono::steady_clock::now() - std::chrono::seconds(10);

  while (!stopping.load(std::memory_order_acquire)) {
    bool did_work = false;
    try {
      if (std::filesystem::is_regular_file(ipc_dir / "shutdown.flag", ec)) {
        (void)writeJsonAtomic(ipc_dir / "agent_stopping.json", {{"ok", true}});
        requestStopAll();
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

      // 3) 分两类扫描：优先处理全部人工接管输入 tk_*.json，再按序入队 RPC 请求 req_*.json
      std::vector<std::pair<std::string, std::filesystem::path>> tk_files;
      std::vector<std::pair<std::string, std::filesystem::path>> req_files;
      for (const auto& entry : std::filesystem::directory_iterator(ipc_dir, ec)) {
        if (!entry.is_regular_file(ec)) continue;
        const std::string fn = dsh::utf::wideToUtf8(entry.path().filename().wstring());
        if (fn.starts_with("tk_") && fn.ends_with(".json")) {
          tk_files.emplace_back(fn, entry.path());
        } else if (fn.starts_with("req_") && fn.ends_with(".json")) {
          req_files.emplace_back(fn, entry.path());
        }
      }
      std::sort(tk_files.begin(), tk_files.end(), [](const auto& a, const auto& b) {
        const uint64_t sa = parseSeqFromFilename(a.first, "tk_", ".json");
        const uint64_t sb = parseSeqFromFilename(b.first, "tk_", ".json");
        return sa != sb ? sa < sb : a.first < b.first;
      });
      std::sort(req_files.begin(), req_files.end(), [](const auto& a, const auto& b) {
        const uint64_t sa = parseSeqFromFilename(a.first, "req_", ".json");
        const uint64_t sb = parseSeqFromFilename(b.first, "req_", ".json");
        return sa != sb ? sa < sb : a.first < b.first;
      });

      for (const auto& [fn, path] : tk_files) {
        (void)fn;
        std::vector<uint8_t> raw;
        if (readFileBytes(path, raw)) {
          std::filesystem::remove(path, ec);
          try {
            CuaTakeoverEvent ev;
            if (deserializeTakeoverEvent(nlohmann::json::parse(raw.begin(), raw.end()), ev)) {
              (void)backend.sendTakeoverEvent(ev);
              did_work = true;
            }
          } catch (...) {}
        }
      }
      for (const auto& [fn, path] : req_files) {
        (void)fn;
        std::vector<uint8_t> raw;
        if (readFileBytes(path, raw)) {
          std::filesystem::remove(path, ec);
          try {
            PendingRpc job;
            if (deserializeBackendRequest(nlohmann::json::parse(raw.begin(), raw.end()), job.req, job.req_id)) {
              job.req.dsh_home = ipc_dir;
              {
                std::scoped_lock lk(rpc_mu);
                rpc_queue.push_back(std::move(job));
              }
              rpc_cv.notify_one();
              did_work = true;
            }
          } catch (...) {}
        }
      }
    } catch (...) {
    }

    if (!did_work) std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }

  requestStopAll();
  stop_src.request_stop();
  if (preview_thread.joinable()) preview_thread.join();
  if (rpc_worker.joinable()) rpc_worker.join();
  backend.releaseAllInputs();
  backend.shutdownOverlays();
  return 0;
}

// 模式 B：反向 TCP + 256-bit Token 代理循环（--connect <host:port> --token <hex>）
int runTcpRemoteAgent(const std::string& host_port, std::string& token) {
  struct TokenWiper {
    std::string& ref;
    ~TokenWiper() {
      if (!ref.empty()) {
        dsh::crypto::secureWipeMemory(ref.data(), ref.size());
        ref.clear();
      }
    }
  } token_wiper{token};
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
  const std::string comp_name = localComputerName();
  auto ch = std::make_shared<CuaSecureTcpChannel>();
  const bool hs_ok = ch->handshakeAsAgent(static_cast<uintptr_t>(s), token, comp_name, env, 5000);
  // 握手完成后立即擦除进程内存中的 256-bit 配对 Token
  if (!token.empty()) {
    dsh::crypto::secureWipeMemory(token.data(), token.size());
    token.clear();
  }
  if (!hs_ok) {
    std::cerr << "Mutual authentication / AES-256-GCM handshake rejected by host\n";
    return 6;  // ch 析构自动关闭套接字并擦除密钥
  }
  std::cout << "Connected to DSH-N host " << host_port << " as " << comp_name << " (AES-256-GCM)\n";

  std::atomic<bool> stopping{false};
  std::atomic<bool> stream_enabled{false};
  std::atomic<int> stream_fps{8};
  std::atomic<int> stream_max_w{960};
  std::atomic<int> stream_q{72};

  // 独立 RPC 执行工作线程：彻底消除 TCP 接收线程队头阻塞，确保 Ping / StreamCtrl / TakeoverInput / Shutdown 实时响应
  struct PendingRpc {
    uint64_t req_id = 0;
    CuaBackendRequest req;
  };
  std::mutex rpc_mu;
  std::condition_variable rpc_cv;
  std::deque<PendingRpc> rpc_queue;
  auto requestStopAll = [&]() {
    {
      std::scoped_lock lk(rpc_mu);
      stopping.store(true, std::memory_order_release);
    }
    rpc_cv.notify_all();
  };

  std::error_code tmp_ec;
  const auto tmp_base = std::filesystem::temp_directory_path(tmp_ec);
  const std::filesystem::path tmp_home =
      (tmp_ec ? std::filesystem::path(".") : tmp_base) / "dsh_cua_remote_cache";

  std::thread preview_thread([&]() {
    uint64_t last_hash = 0;
    while (!stopping.load(std::memory_order_acquire)) {
      if (stream_enabled.load(std::memory_order_acquire)) {
        try {
          CuaPreviewFrame frame;
          if (backend.captureDesktopPreviewJpeg(stream_max_w.load(), stream_q.load(), frame, last_hash)) {
            const auto packed = packJsonAndBlob(
                {{"width", frame.width}, {"height", frame.height}, {"title", comp_name}}, frame.jpeg_bytes);
            if (!ch->sendFrame(CuaRpcFrameType::PreviewFrame, packed)) {
              requestStopAll();
              break;
            }
          }
        } catch (...) {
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

  std::thread rpc_worker([&]() {
    for (;;) {
      PendingRpc job;
      {
        std::unique_lock lk(rpc_mu);
        rpc_cv.wait(lk, [&]() { return stopping.load(std::memory_order_acquire) || !rpc_queue.empty(); });
        if (stopping.load(std::memory_order_acquire) && rpc_queue.empty()) break;
        job = std::move(rpc_queue.front());
        rpc_queue.pop_front();
      }
      if (stopping.load(std::memory_order_acquire)) break;
      try {
        const auto resp = backend.execute(job.req, stop_src.get_token());
        const auto packed = serializeBackendResponse(job.req_id, resp);
        if (!ch->sendFrame(CuaRpcFrameType::RpcResp, packed)) {
          requestStopAll();
          break;
        }
      } catch (...) {
        CuaBackendResponse err_resp;
        err_resp.ok = false;
        err_resp.error_code = "REMOTE_EXEC_ERROR";
        err_resp.error_message = "Unexpected exception while executing remote CUA request";
        err_resp.output = err_resp.error_code + ": " + err_resp.error_message;
        try {
          const auto packed = serializeBackendResponse(job.req_id, err_resp);
          if (!ch->sendFrame(CuaRpcFrameType::RpcResp, packed)) {
            requestStopAll();
            break;
          }
        } catch (...) {
          requestStopAll();
          break;
        }
      }
    }
  });

  auto last_rx = std::chrono::steady_clock::now();
  while (!stopping.load(std::memory_order_acquire)) {
    CuaRpcFrame fr;
    const CuaRecvStatus st = ch->recvFrame(fr, 1000);
    if (st == CuaRecvStatus::ClosedOrError) break;
    if (st == CuaRecvStatus::Timeout) {
      if (std::chrono::steady_clock::now() - last_rx >= std::chrono::seconds(20)) break;
      continue;
    }
    last_rx = std::chrono::steady_clock::now();
    if (fr.type == CuaRpcFrameType::Shutdown) {
      break;
    } else if (fr.type == CuaRpcFrameType::Ping) {
      if (!ch->sendFrame(CuaRpcFrameType::Pong, {})) break;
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
        PendingRpc job;
        if (deserializeBackendRequest(nlohmann::json::parse(fr.payload.begin(), fr.payload.end()), job.req, job.req_id)) {
          job.req.dsh_home = tmp_home;
          {
            std::scoped_lock lk(rpc_mu);
            rpc_queue.push_back(std::move(job));
          }
          rpc_cv.notify_one();
        }
      } catch (...) {}
    }
  }

  requestStopAll();
  stop_src.request_stop();
  ch->close(false);
  if (preview_thread.joinable()) preview_thread.join();
  if (rpc_worker.joinable()) rpc_worker.join();
  backend.releaseAllInputs();
  backend.shutdownOverlays();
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
  struct MainTokenWiper {
    std::string& ref;
    ~MainTokenWiper() {
      if (!ref.empty()) {
        dsh::crypto::secureWipeMemory(ref.data(), ref.size());
        ref.clear();
      }
    }
  } main_token_wiper{token};
#ifdef _WIN32
  // Windows 下直接解析 UTF-16 命令行，杜绝非 UTF-8 系统代码页破坏中文/非 ASCII --ipc-dir 路径
  int wargc = 0;
  LPWSTR* wargv = CommandLineToArgvW(GetCommandLineW(), &wargc);
  struct WideArgvGuard {
    LPWSTR* ptr = nullptr;
    ~WideArgvGuard() {
      if (ptr) LocalFree(ptr);
    }
  } wargv_guard{wargv};
  for (int i = 1; i < wargc; ++i) {
    const std::wstring_view wa = wargv[i];
    if (wa == L"--version" || wa == L"-v") {
      std::cout << "dsh_cua_agent " DSH_APP_VERSION "\n";
      return 0;
    }
    if (wa == L"--ipc-dir" && i + 1 < wargc) {
      ipc_dir = std::filesystem::path(wargv[++i]);
    } else if (wa == L"--connect" && i + 1 < wargc) {
      connect_addr = dsh::utf::wideToUtf8(wargv[++i]);
    } else if (wa == L"--token" && i + 1 < wargc) {
      wchar_t* tok_w = wargv[++i];
      token = dsh::utf::wideToUtf8(tok_w);
      dsh::crypto::secureWipeMemory(tok_w, std::wcslen(tok_w) * sizeof(wchar_t));
    }
  }
  // 同步擦除窄字符 argv 中的明文 --token 副本
  for (int i = 1; i + 1 < argc; ++i) {
    if (std::string_view(argv[i]) == "--token") {
      char* tok_a = argv[++i];
      dsh::crypto::secureWipeMemory(tok_a, std::strlen(tok_a));
    }
  }
#else
  for (int i = 1; i < argc; ++i) {
    const std::string_view a = argv[i];
    if (a == "--version" || a == "-v") {
      std::cout << "dsh_cua_agent " DSH_APP_VERSION "\n";
      return 0;
    }
    if (a == "--ipc-dir" && i + 1 < argc) ipc_dir = std::filesystem::path(argv[++i]);
    else if (a == "--connect" && i + 1 < argc) connect_addr = argv[++i];
    else if (a == "--token" && i + 1 < argc) {
      char* tok_arg = argv[++i];
      token = tok_arg;
      dsh::crypto::secureWipeMemory(tok_arg, std::strlen(tok_arg));
    }
  }
#endif

  if (!ipc_dir.empty()) return runMappedFolderAgent(ipc_dir);
  if (!connect_addr.empty() && !token.empty()) return runTcpRemoteAgent(connect_addr, token);

  std::cout << "DSH-N Computer Use Isolated Agent\n"
            << "Usage:\n"
            << "  dsh_cua_agent --ipc-dir <mapped_ipc_dir>\n"
            << "  dsh_cua_agent --connect <host:port> --token <64hex_token>\n";
  return 1;
}
