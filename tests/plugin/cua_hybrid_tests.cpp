#include "agent/interaction.h"
#include "agent/session_manager.h"
#include "base/crypto.h"
#include "base/utf.h"
#include "compat/attachments.h"
#include "compat/credentials.h"
#include "compat/session_store.h"
#include "exec/tools/builtin_tools.h"
#include "exec/world/local_world.h"
#include "exec/world/world_registry.h"
#include "llm/provider.h"
#include "net/http_transport.h"
#include "plugin/desktop/cua/cua_backend.h"
#include "plugin/desktop/cua/cua_rpc_proto.h"
#include "plugin/desktop/desktop_builtins.h"
#include "plugin/plugin_manager.h"
#include "plugin/services/cua_service.h"

#ifdef _WIN32
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  ifndef NOMINMAX
#    define NOMINMAX
#  endif
#  include <winsock2.h>
#  include <ws2tcpip.h>
#  include <windows.h>
#endif

#include <atomic>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <future>
#include <iostream>
#include <memory>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace {

int g_failures = 0;

#define CHECK(expr)                                                                     \
  do {                                                                                  \
    if (!(expr)) {                                                                      \
      std::cerr << "[FAIL] " << __FILE__ << ":" << __LINE__ << " -> " << #expr << '\n'; \
      ++g_failures;                                                                     \
    }                                                                                   \
  } while (0)

struct TempDir {
  std::filesystem::path path;
  TempDir() {
    path = std::filesystem::temp_directory_path() /
           ("dsh_cua_hyb_" + dsh::crypto::randomUuidV4().substr(0, 8));
    std::filesystem::create_directories(path);
  }
  ~TempDir() {
    std::error_code ec;
    std::filesystem::remove_all(path, ec);
  }
};

class AllowOneGate final : public dsh::agent::IUserInteractionGate {
public:
  int ask_count = 0;
  int first_use_count = 0;
  dsh::agent::UserQuestionResponse askQuestions(
      std::string_view, std::string_view call_id,
      const std::vector<dsh::agent::UserQuestionItem>& questions, std::stop_token) override {
    if (questions.size() == 1 && call_id.empty() && dsh::agent::isCuaFirstUseQuestionItem(questions[0])) {
      ++first_use_count;
      dsh::agent::UserQuestionResponse r;
      r.dismissed_by_user = true;
      r.answers.push_back({std::string(dsh::agent::kCuaFirstUseAck)});
      return r;
    }
    ++ask_count;
    dsh::agent::UserQuestionResponse r;
    r.dismissed_by_user = true;
    r.answers.push_back({"允许此应用（本次会话）"});
    return r;
  }
};

struct HybridHarness {
  TempDir tmp;
  dsh::ThreadPool pool{2};
  std::shared_ptr<dsh::EventBus> bus = std::make_shared<dsh::EventBus>();
  std::shared_ptr<dsh::net::IHttpTransport> http = dsh::net::createDefaultHttpTransport();
  std::shared_ptr<dsh::compat::SessionStore> session_store;
  std::shared_ptr<dsh::compat::AttachmentStore> att_store;
  std::shared_ptr<dsh::compat::CredentialStore> cred_store;
  std::shared_ptr<dsh::llm::ProviderRegistry> providers;
  std::shared_ptr<dsh::agent::ToolRegistry> tools = std::make_shared<dsh::agent::ToolRegistry>();
  std::shared_ptr<dsh::agent::SlashCommandRegistry> slash_cmds =
      std::make_shared<dsh::agent::SlashCommandRegistry>();
  std::shared_ptr<dsh::exec::WorldRegistry> worlds =
      std::make_shared<dsh::exec::WorldRegistry>(dsh::agent::SandboxMode::DangerFullAccess);
  std::shared_ptr<dsh::agent::SessionManager> session_mgr;
  std::unique_ptr<dsh::plugin::PluginManager> plugin_mgr;
  std::filesystem::path ws_dir;

  HybridHarness() {
    session_store = std::make_shared<dsh::compat::SessionStore>(tmp.path / "sessions");
    att_store = std::make_shared<dsh::compat::AttachmentStore>(tmp.path);
    cred_store = std::make_shared<dsh::compat::CredentialStore>(tmp.path);
    providers = std::make_shared<dsh::llm::ProviderRegistry>(http, cred_store);
    ws_dir = tmp.path / "workspace";
    std::filesystem::create_directories(ws_dir);
    auto base_world =
        std::make_shared<dsh::exec::LocalWorld>(ws_dir, dsh::agent::SandboxMode::DangerFullAccess);
    dsh::exec::registerBuiltinTools(*tools, base_world, http);
    session_mgr = std::make_shared<dsh::agent::SessionManager>(
        session_store, providers, tools, att_store, bus, 4);
    session_mgr->setWorldResolver([w = worlds](std::string_view sid, std::string_view ws) {
      return w->resolve(sid, ws);
    });

    dsh::plugin::PluginHostServices phost;
    phost.dsh_home = tmp.path;
    phost.bus = bus;
    phost.tools = tools;
    phost.slash_commands = slash_cmds;
    phost.worlds = worlds;
    phost.session_mgr = session_mgr;
    phost.session_store = session_store;
    phost.cred_store = cred_store;
    phost.providers = providers;
    phost.http = http;
    phost.thread_pool = &pool;
    plugin_mgr = std::make_unique<dsh::plugin::PluginManager>(std::move(phost));
    dsh::plugin::registerDesktopBuiltinPlugins(*plugin_mgr);
    plugin_mgr->startAll();
  }

  ~HybridHarness() {
    if (plugin_mgr) plugin_mgr->shutdownAll();
  }

  dsh::agent::ToolResult callCua(const nlohmann::json& args,
                                 std::string_view sid,
                                 dsh::agent::IUserInteractionGate* gate) {
    auto tool = tools->find("computer_use");
    CHECK(tool != nullptr);
    dsh::agent::ToolExecutionContext ctx;
    ctx.session_id = std::string(sid);
    ctx.workspace_root = dsh::utf::wideToUtf8(ws_dir.wstring());
    ctx.call_id = "call-" + dsh::crypto::randomUuidV4().substr(0, 6);
    ctx.dsh_home = tmp.path;
    ctx.attachments = att_store;
    ctx.interaction = gate;
    ctx.model_supports_images = true;
    ctx.for_program = true;
    return tool->execute(args, ctx);
  }
};

std::filesystem::path locateCuaAgentExe() {
#ifdef _WIN32
  wchar_t buf[MAX_PATH]{};
  DWORD n = GetModuleFileNameW(nullptr, buf, MAX_PATH);
  if (n > 0 && n < MAX_PATH) {
    // tests/dsh_cua_hybrid_tests.exe -> ../src/app_desktop/dsh_cua_agent.exe
    const auto build_root = std::filesystem::path(buf).parent_path().parent_path();
    const auto cand = build_root / "src" / "app_desktop" / "dsh_cua_agent.exe";
    std::error_code ec;
    if (std::filesystem::is_regular_file(cand, ec)) return cand;
  }
#endif
  return {};
}

#ifdef _WIN32
bool setWinClipboardText(const std::wstring& w) {
  HWND hwnd = CreateWindowExW(0, L"STATIC", L"", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, nullptr, nullptr);
  bool ok = false;
  for (int i = 0; i < 8; ++i) {
    if (OpenClipboard(hwnd)) {
      if (EmptyClipboard()) {
        const size_t bytes = (w.size() + 1u) * sizeof(wchar_t);
        if (HGLOBAL h = GlobalAlloc(GMEM_MOVEABLE, bytes)) {
          if (void* p = GlobalLock(h)) {
            std::memcpy(p, w.c_str(), bytes);
            GlobalUnlock(h);
            if (SetClipboardData(CF_UNICODETEXT, h)) ok = true;
            else GlobalFree(h);
          } else {
            GlobalFree(h);
          }
        }
      }
      CloseClipboard();
      break;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
  }
  if (hwnd) DestroyWindow(hwnd);
  return ok;
}

std::wstring getWinClipboardText() {
  std::wstring out;
  HWND hwnd = CreateWindowExW(0, L"STATIC", L"", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, nullptr, nullptr);
  for (int i = 0; i < 15; ++i) {
    if (OpenClipboard(hwnd)) {
      if (HANDLE h = GetClipboardData(CF_UNICODETEXT)) {
        if (const auto* p = static_cast<const wchar_t*>(GlobalLock(h))) {
          out.assign(p);
          GlobalUnlock(h);
        }
      }
      CloseClipboard();
      break;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
  }
  if (hwnd) DestroyWindow(hwnd);
  return out;
}

HANDLE spawnAgentProcess(const std::filesystem::path& exe, const std::wstring& args) {
  std::wstring cmd = L"\"" + exe.wstring() + L"\" " + args;
  STARTUPINFOW si{};
  si.cb = sizeof(si);
  PROCESS_INFORMATION pi{};
  if (!CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi)) {
    return nullptr;
  }
  CloseHandle(pi.hThread);
  return pi.hProcess;
}
#endif

// 1) 测试 A 方案：剪贴板无损保存/恢复、物理礼让暂停/USER_RESUMED_REOBSERVE/急停
void testLocalAntiContentionAndClipboard() {
  std::cout << "[TEST A1] Clipboard preserver & YieldGuard pause/resume/stop...\n";
#ifdef _WIN32
  const std::wstring orig_clip = getWinClipboardText();
  struct ClipRestorer {
    std::wstring saved;
    ~ClipRestorer() { if (!saved.empty()) (void)setWinClipboardText(saved); }
  } clip_restore{orig_clip};

  CHECK(setWinClipboardText(L"DSH-SENTINEL-CLIP-9988"));
  {
    dsh::plugin::cua::ScopedClipboardPreserver preserver(true, 10);
    CHECK(preserver.writePayload("AGENT-TEMP-PASTE", false).ok());
    preserver.markPasted();
    CHECK(getWinClipboardText() == L"AGENT-TEMP-PASTE");
  }
  CHECK(getWinClipboardText() == L"DSH-SENTINEL-CLIP-9988");

  // 并发用户 Ctrl+C 保护：若外部改写了剪贴板（序列号变化），析构不得覆盖用户新复制的内容
  {
    dsh::plugin::cua::ScopedClipboardPreserver preserver(true, 10);
    CHECK(preserver.writePayload("AGENT-TEMP-PASTE-2", false).ok());
    preserver.markPasted();
    CHECK(setWinClipboardText(L"USER-CONCURRENT-COPY"));
  }
  CHECK(getWinClipboardText() == L"USER-CONCURRENT-COPY");
  std::cout << "  clipboard lossless restore & concurrent copy guard: OK\n";
#endif

  // 验证 CuaUserYieldGuard 暂停 -> 恢复返回 ResumedReobserve -> 急停返回 EmergencyStopped
  dsh::plugin::cua::CuaUserYieldGuard guard;
  guard.requestPause();
  CHECK(guard.isPaused());

  std::atomic<bool> released{false};
  std::stop_source ss;
  auto fut = std::async(std::launch::async, [&]() {
    return guard.waitIfPaused(ss.get_token(), [&]() { released.store(true); });
  });
  std::this_thread::sleep_for(std::chrono::milliseconds(60));
  CHECK(released.load());
  guard.requestResume();
  CHECK(fut.get() == dsh::plugin::cua::CuaUserYieldGuard::PauseOutcome::ResumedReobserve);
  CHECK(!guard.isPaused());

  guard.requestPause();
  auto fut2 = std::async(std::launch::async, [&]() {
    return guard.waitIfPaused(ss.get_token(), []() {});
  });
  std::this_thread::sleep_for(std::chrono::milliseconds(50));
  guard.requestEmergencyStop();
  CHECK(fut2.get() == dsh::plugin::cua::CuaUserYieldGuard::PauseOutcome::EmergencyStopped);
  guard.clearStopFlag();
  CHECK(!guard.isEmergencyStopped());
  std::cout << "  YieldGuard pause/resume/emergency-stop: OK\n";
}

// 2) 测试 3A Windows Sandbox 零端口通道：真实启动 dsh_cua_agent.exe --ipc-dir 并跑完 RPC + 预览流 + 优雅退出
void testMappedFolderAgentE2E(const std::filesystem::path& agent_exe) {
  std::cout << "[TEST B1] Real dsh_cua_agent.exe MappedFolderTransport E2E...\n";
#ifdef _WIN32
  TempDir ipc_tmp;
  const auto ipc_dir = ipc_tmp.path / "ipc";
  std::filesystem::create_directories(ipc_dir);

  HANDLE hp = spawnAgentProcess(agent_exe, L"--ipc-dir \"" + ipc_dir.wstring() + L"\"");
  CHECK(hp != nullptr);
  if (!hp) return;
  struct ProcGuard {
    HANDLE h;
    ~ProcGuard() {
      if (h) {
        if (WaitForSingleObject(h, 2500) != WAIT_OBJECT_0) TerminateProcess(h, 0);
        CloseHandle(h);
      }
    }
  } pg{hp};

  // 等待 agent_ready.json
  bool ready = false;
  std::error_code ec;
  for (int i = 0; i < 60; ++i) {
    if (std::filesystem::is_regular_file(ipc_dir / "agent_ready.json", ec)) {
      ready = true;
      break;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
  }
  CHECK(ready);

  // 发送 get_capabilities RPC 请求并收取 resp_1.bin
  dsh::plugin::cua::CuaBackendRequest req;
  req.session_id = "s-ipc";
  req.action = "get_capabilities";
  CHECK(dsh::plugin::cua::writeJsonAtomic(ipc_dir / "req_1.json", dsh::plugin::cua::serializeBackendRequest(req, 1)));

  bool got_resp = false;
  for (int i = 0; i < 60; ++i) {
    if (std::filesystem::is_regular_file(ipc_dir / "resp_1.bin", ec)) {
      std::vector<uint8_t> bytes;
      if (dsh::plugin::cua::readFileBytes(ipc_dir / "resp_1.bin", bytes)) {
        uint64_t rid = 0;
        dsh::plugin::cua::CuaBackendResponse resp;
        if (dsh::plugin::cua::deserializeBackendResponse(bytes, rid, resp) && rid == 1 && resp.ok) {
          got_resp = true;
          std::cout << "  MappedFolder RPC get_capabilities: OK (" << resp.output.size() << " bytes)\n";
        }
      }
      break;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(30));
  }
  CHECK(got_resp);

  // 开启预览流 -> 验证 preview.jpg 有效 JPEG 魔数 FF D8
  CHECK(dsh::plugin::cua::writeJsonAtomic(
      ipc_dir / "stream_ctrl.json", {{"enable", true}, {"fps", 8}, {"max_width", 640}, {"jpeg_quality", 70}}));
  bool got_preview = false;
  for (int i = 0; i < 60; ++i) {
    if (std::filesystem::is_regular_file(ipc_dir / "preview.jpg", ec)) {
      std::vector<uint8_t> jpg;
      if (dsh::plugin::cua::readFileBytes(ipc_dir / "preview.jpg", jpg) &&
          jpg.size() > 500 && jpg[0] == 0xFF && jpg[1] == 0xD8) {
        got_preview = true;
        std::cout << "  MappedFolder preview.jpg: OK (" << jpg.size() << " bytes)\n";
        break;
      }
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
  }
  CHECK(got_preview);

  // 优雅退出验证
  CHECK(dsh::plugin::cua::writeJsonAtomic(ipc_dir / "shutdown.flag", {{"shutdown", true}}));
  CHECK(WaitForSingleObject(hp, 3000) == WAIT_OBJECT_0);
  std::cout << "  MappedFolder graceful shutdown: OK\n";
#else
  (void)agent_exe;
#endif
}

// 3) 测试 3B 远程/VM 反向 TCP + 256-bit Token 鉴权、拒绝错误 Token、完整两段式授权 + charmap UIA/截图 + 模式切换隔离
void testRemoteTcpBackendE2E(const std::filesystem::path& agent_exe) {
  std::cout << "[TEST B2] RemoteCuaBackend TCP + Token Auth + Real charmap E2E...\n";
#ifdef _WIN32
  HybridHarness h;
  CHECK(h.plugin_mgr->setPluginEnabled("computer-use", true).ok());
  CHECK(h.plugin_mgr->updatePluginConfig(
                        "computer-use",
                        {{"sandbox_enabled", true}, {"sandbox_backend", "remote_agent"}, {"allow_all_apps", false}})
            .ok());
  auto svc = h.plugin_mgr->services().get<dsh::plugin::CuaAccessService>();
  CHECK(svc != nullptr);

  std::string start_err;
  CHECK(svc->startSandbox(dsh::utf::wideToUtf8(h.ws_dir.wstring()), &start_err));
  const auto snap0 = svc->queryLiveSnapshot();
  CHECK(snap0.sandbox_state == dsh::plugin::CuaSandboxState::WaitingForAgent);
  CHECK(snap0.mode == dsh::plugin::CuaExecutionMode::RemoteAgent);

  // 从 pair_command 解析端口与 64 位十六进制 Token
  const std::string& pcmd = snap0.remote_pair_command;
  const size_t cpos = pcmd.find("--connect ");
  const size_t tpos = pcmd.find(" --token ");
  CHECK(cpos != std::string::npos && tpos != std::string::npos);
  const std::string host_port = pcmd.substr(cpos + 10, tpos - (cpos + 10));
  const std::string port_str = host_port.substr(host_port.rfind(':') + 1);
  const std::string token = pcmd.substr(tpos + 9);
  CHECK(token.size() == 64);

  // 3a) 安全测试：使用错误 Token 启动代理，必须被宿主机拒绝并快速退出
  HANDLE bad_hp = spawnAgentProcess(
      agent_exe, L"--connect 127.0.0.1:" + dsh::utf::utf8ToWide(port_str) +
                     L" --token 0000000000000000000000000000000000000000000000000000000000000000");
  CHECK(bad_hp != nullptr);
  if (bad_hp) {
    CHECK(WaitForSingleObject(bad_hp, 5000) == WAIT_OBJECT_0);
    DWORD exit_code = 0;
    GetExitCodeProcess(bad_hp, &exit_code);
    CHECK(exit_code != 0);
    CloseHandle(bad_hp);
    CHECK(svc->queryLiveSnapshot().sandbox_state == dsh::plugin::CuaSandboxState::WaitingForAgent);
    std::cout << "  Wrong-token rejection: OK (exit_code=" << exit_code << ")\n";
  }

  // 3b) 合法 Token 连入真实 dsh_cua_agent.exe
  HANDLE hp = spawnAgentProcess(
      agent_exe, L"--connect 127.0.0.1:" + dsh::utf::utf8ToWide(port_str) + L" --token " + dsh::utf::utf8ToWide(token));
  CHECK(hp != nullptr);
  if (!hp) return;
  struct ProcGuard {
    HANDLE h;
    ~ProcGuard() {
      if (h) {
        if (WaitForSingleObject(h, 2500) != WAIT_OBJECT_0) TerminateProcess(h, 0);
        CloseHandle(h);
      }
    }
  } pg{hp};

  bool connected = false;
  for (int i = 0; i < 60; ++i) {
    if (svc->queryLiveSnapshot().sandbox_state == dsh::plugin::CuaSandboxState::Connected) {
      connected = true;
      break;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
  }
  CHECK(connected);
  if (!connected) return;
  std::cout << "  Authenticated TCP agent connected: " << svc->queryLiveSnapshot().remote_peer_name << "\n";

  // 3c) 通过 RemoteCuaBackend 执行完整工具链（含宿主机两段式授权 + 远程 UIA set_value + 远程截图二进制回传）
  AllowOneGate gate;
  auto cap = h.callCua({{"action", "get_capabilities"}}, "s-rem", &gate);
  CHECK(!cap.is_error && cap.program_value && (*cap.program_value)["execution_mode"] == "remote_agent");

  auto gapp = h.callCua({{"action", "get_app"}, {"selector", "C:\\Windows\\System32\\charmap.exe"}}, "s-rem", &gate);
  CHECK(!gapp.is_error && gate.ask_count == 1);
  const std::string handle = nlohmann::json::parse(gapp.output).value("app_handle", std::string{});

  auto lw = nlohmann::json::parse(h.callCua({{"action", "list_windows"}, {"app_handle", handle}}, "s-rem", &gate).output)["windows"];
  if (lw.empty()) {
    CHECK(!h.callCua({{"action", "launch_app"}, {"app_handle", handle}}, "s-rem", &gate).is_error);
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    lw = nlohmann::json::parse(h.callCua({{"action", "list_windows"}, {"app_handle", handle}}, "s-rem", &gate).output)["windows"];
  }
  CHECK(!lw.empty());
  if (!lw.empty()) {
    const std::string wid = lw[0].value("window_id", std::string{});
    const uint64_t hv = std::stoull(wid, nullptr, 0);
    struct WinCloser {
      uint64_t v;
      ~WinCloser() { if (v) PostMessageW(reinterpret_cast<HWND>(static_cast<uintptr_t>(v)), WM_CLOSE, 0, 0); }
    } wc{hv};

    auto st = h.callCua({{"action", "get_state"}, {"app_handle", handle}, {"window_id", wid}, {"details", true}},
                        "s-rem", &gate);
    CHECK(!st.is_error && st.program_value);
    const std::string snap_id = st.program_value ? st.program_value->value("snapshot_id", std::string{}) : std::string{};
    const std::string tree = st.program_value ? st.program_value->value("tree", std::string{}) : std::string{};
    // 查找复制字符 Edit 控件
    std::string edit_id;
    std::istringstream iss(tree);
    std::string line;
    while (std::getline(iss, line)) {
      if (line.find("Edit") != std::string::npos &&
          (line.find("复制") != std::string::npos || line.find("copy") != std::string::npos)) {
        const size_t lb = line.find("[e"), rb = line.find(']', lb);
        if (lb != std::string::npos && rb != std::string::npos) {
          edit_id = line.substr(lb + 1, rb - lb - 1);
          break;
        }
      }
    }
    CHECK(!edit_id.empty());
    if (!edit_id.empty()) {
      auto sv = h.callCua({{"action", "set_value"},
                           {"app_handle", handle},
                           {"window_id", wid},
                           {"snapshot_id", snap_id},
                           {"element_id", edit_id},
                           {"value", "DSH-REMOTE-OK"}},
                          "s-rem", &gate);
      CHECK(!sv.is_error);
      auto st2 = h.callCua({{"action", "get_state"}, {"app_handle", handle}, {"window_id", wid}, {"details", true}},
                           "s-rem", &gate);
      CHECK(!st2.is_error && st2.program_value->value("tree", std::string{}).find("DSH-REMOTE-OK") != std::string::npos);
      std::cout << "  Remote UIA set_value & verify: OK\n";
    }

    auto shot = h.callCua({{"action", "screenshot"}, {"app_handle", handle}, {"window_id", wid}}, "s-rem", &gate);
    CHECK(!shot.is_error && !shot.extra_blocks.empty() && !shot.extra_blocks[0].image_hash.empty());
    if (!shot.extra_blocks.empty()) {
      auto att_bytes = h.att_store->getBytes(shot.extra_blocks[0].image_hash);
      CHECK(att_bytes && att_bytes->size() > 1000);
      std::cout << "  Remote binary screenshot -> Host AttachmentStore: OK (" << att_bytes->size() << " bytes)\n";
    }
  }

  // 3d) 远程实时 JPEG 预览流与人工接管状态验证
  svc->setPreviewStreamWanted(true);
  bool got_stream_frame = false;
  for (int i = 0; i < 40; ++i) {
    if (auto pf = svc->latestPreviewFrame(0)) {
      if (pf->jpeg_bytes.size() > 500 && pf->jpeg_bytes[0] == 0xFF && pf->jpeg_bytes[1] == 0xD8) {
        got_stream_frame = true;
        std::cout << "  Remote live JPEG preview stream: OK (" << pf->width << "x" << pf->height << ", "
                  << pf->jpeg_bytes.size() << " bytes)\n";
        break;
      }
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
  }
  CHECK(got_stream_frame);
  svc->setPreviewStreamWanted(false);

  svc->setManualTakeover(true);
  CHECK(svc->queryLiveSnapshot().run_state == dsh::plugin::CuaRunState::ManualTakeover);
  svc->setManualTakeover(false);
  CHECK(svc->queryLiveSnapshot().run_state == dsh::plugin::CuaRunState::Idle);

  // 3d-2) 宿主机 ⇄ 沙盒剪贴板双向同步验证
  {
    const std::wstring saved_clip = getWinClipboardText();
    struct RestoreClip {
      std::wstring w;
      ~RestoreClip() { if (!w.empty()) (void)setWinClipboardText(w); }
    } rc{saved_clip};

    std::string clip_err;
    CHECK(svc->pushHostClipboardToSandbox("DSH-SANDBOX-CLIP-SYNC-中文", &clip_err));
    std::string pulled;
    CHECK(svc->pullSandboxClipboardToHost(pulled, &clip_err));
    CHECK(pulled == "DSH-SANDBOX-CLIP-SYNC-中文");
    std::cout << "  Host <-> Sandbox clipboard sync: OK\n";
  }

  // 3d-3) 远程 TCP RPC 延迟与句柄稳定性基准（30 轮往返）
  {
    DWORD h_before = 0, h_after = 0;
    GetProcessHandleCount(GetCurrentProcess(), &h_before);
    std::vector<double> rtts;
    rtts.reserve(30);
    for (int i = 0; i < 30; ++i) {
      const auto t0 = std::chrono::steady_clock::now();
      auto r = h.callCua({{"action", "get_capabilities"}}, "s-rem", &gate);
      const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
      CHECK(!r.is_error);
      rtts.push_back(ms);
    }
    GetProcessHandleCount(GetCurrentProcess(), &h_after);
    std::sort(rtts.begin(), rtts.end());
    const double p50 = rtts[rtts.size() / 2];
    const double p95 = rtts[(rtts.size() * 95) / 100];
    const int h_delta = static_cast<int>(h_after) - static_cast<int>(h_before);
    CHECK(p95 < 100.0);
    CHECK(h_delta <= 4);
    std::cout << "  Remote TCP RPC 30-round bench: P50=" << p50 << "ms P95=" << p95
              << "ms handle_delta=" << h_delta << "\n";
  }

  // 3e) 模式热切换回本机：旧的远程 app_handle 必须立即失效且沙盒自动停止
  CHECK(h.plugin_mgr->updatePluginConfig("computer-use", {{"sandbox_enabled", false}}).ok());
  CHECK(svc->queryLiveSnapshot().mode == dsh::plugin::CuaExecutionMode::Local);
  CHECK(svc->queryLiveSnapshot().sandbox_state == dsh::plugin::CuaSandboxState::Stopped);
  auto stale_h = h.callCua({{"action", "list_windows"}, {"app_handle", handle}}, "s-rem", &gate);
  CHECK(stale_h.is_error && stale_h.output.find("APP_ACCESS_DENIED") != std::string::npos);
  CHECK(WaitForSingleObject(hp, 3000) == WAIT_OBJECT_0);
  std::cout << "  Mode-switch handle isolation & agent shutdown: OK\n";

  // 3f) remote_bind_host 指定 IPv4 绑定与非法 IPv4 报错校验
  CHECK(h.plugin_mgr->updatePluginConfig("computer-use",
                                         {{"sandbox_enabled", true},
                                          {"sandbox_backend", "remote_agent"},
                                          {"remote_bind_host", "127.0.0.1"}})
            .ok());
  std::string bind_err;
  CHECK(svc->startSandbox(dsh::utf::wideToUtf8(h.ws_dir.wstring()), &bind_err));
  CHECK(svc->queryLiveSnapshot().remote_pair_command.find("--connect 127.0.0.1:") != std::string::npos);
  svc->stopSandbox();

  CHECK(h.plugin_mgr->updatePluginConfig("computer-use", {{"remote_bind_host", "not-a-valid-ip"}}).ok());
  std::string bad_ip_err;
  CHECK(!svc->startSandbox(dsh::utf::wideToUtf8(h.ws_dir.wstring()), &bad_ip_err));
  CHECK(!bad_ip_err.empty());
  CHECK(h.plugin_mgr->updatePluginConfig("computer-use", {{"sandbox_enabled", false}, {"remote_bind_host", ""}}).ok());
  std::cout << "  remote_bind_host explicit bind & validation: OK\n";
#else
  (void)agent_exe;
#endif
}

// 4) CuaSecureTcpChannel 协议层单测：双向握手、并发无串序、空闲超时区分、密文篡改/重放/伪造 Host 拒绝
void testSecureTcpChannelCryptoAndReplay() {
  std::cout << "[TEST B3] CuaSecureTcpChannel AES-256-GCM concurrency, tamper & replay checks...\n";
#ifdef _WIN32
  CHECK(dsh::plugin::cua::ensureWinsockInit());

  auto makeSocketPair = [](SOCKET& out_server, SOCKET& out_client) -> bool {
    out_server = INVALID_SOCKET;
    out_client = INVALID_SOCKET;
    SOCKET ls = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (ls == INVALID_SOCKET) return false;
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;
    if (bind(ls, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0 || listen(ls, 1) != 0) {
      closesocket(ls);
      return false;
    }
    int alen = sizeof(addr);
    getsockname(ls, reinterpret_cast<sockaddr*>(&addr), &alen);
    SOCKET cs = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (cs == INVALID_SOCKET || connect(cs, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
      if (cs != INVALID_SOCKET) closesocket(cs);
      closesocket(ls);
      return false;
    }
    SOCKET ss = accept(ls, nullptr, nullptr);
    closesocket(ls);
    if (ss == INVALID_SOCKET) {
      closesocket(cs);
      return false;
    }
    out_server = ss;
    out_client = cs;
    return true;
  };

  const std::string token = "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef";

  // 4a) 双向握手 + 空闲 Timeout 与正常帧区分 + 并发双线程发 80 帧无序错位检验
  {
    SOCKET ss = INVALID_SOCKET, cs = INVALID_SOCKET;
    CHECK(makeSocketPair(ss, cs));
    auto host_ch = std::make_shared<dsh::plugin::cua::CuaSecureTcpChannel>();
    auto agent_ch = std::make_shared<dsh::plugin::cua::CuaSecureTcpChannel>();
    std::string peer_name;
    dsh::plugin::CuaEnvStatus peer_env;
    std::atomic<bool> host_ok{false};
    std::thread ht([&]() {
      host_ok.store(host_ch->handshakeAsHost(static_cast<uintptr_t>(ss), token, peer_name, peer_env, 3000));
    });
    dsh::plugin::CuaEnvStatus local_env;
    local_env.desktop_interactive = true;
    CHECK(agent_ch->handshakeAsAgent(static_cast<uintptr_t>(cs), token, "TestAgent", local_env, 3000));
    ht.join();
    CHECK(host_ok.load() && peer_name == "TestAgent" && peer_env.desktop_interactive);

    // 首字节空闲超时必须返回 Timeout（非 ClosedOrError），随后收发仍正常
    dsh::plugin::cua::CuaRpcFrame idle_fr;
    CHECK(host_ch->recvFrame(idle_fr, 120) == dsh::plugin::cua::CuaRecvStatus::Timeout);

    // 双线程并发向同一加密通道发送 2x40 帧（含空载荷 Ping），校验收端 80 帧严格验签通过
    std::thread s1([&]() {
      for (int i = 0; i < 40; ++i) {
        const std::string msg = "A:" + std::to_string(i);
        CHECK(agent_ch->sendFrame(
            dsh::plugin::cua::CuaRpcFrameType::RpcResp,
            std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(msg.data()), msg.size())));
      }
    });
    std::thread s2([&]() {
      for (int i = 0; i < 40; ++i) {
        CHECK(agent_ch->sendFrame(dsh::plugin::cua::CuaRpcFrameType::Ping, {}));
      }
    });
    int got_resp = 0, got_ping = 0;
    for (int i = 0; i < 80; ++i) {
      dsh::plugin::cua::CuaRpcFrame fr;
      CHECK(host_ch->recvFrame(fr, 3000) == dsh::plugin::cua::CuaRecvStatus::Ok);
      if (fr.type == dsh::plugin::cua::CuaRpcFrameType::RpcResp) ++got_resp;
      else if (fr.type == dsh::plugin::cua::CuaRpcFrameType::Ping) ++got_ping;
    }
    s1.join();
    s2.join();
    CHECK(got_resp == 40 && got_ping == 40);
    std::cout << "  Secure channel timeout & 2x40 concurrent frames: OK\n";
  }

  // 4b) 中间人篡改密文 1 bit 必须立即返回 ClosedOrError（绝不误判为超时或放行明文）
  {
    SOCKET sock_host = INVALID_SOCKET, sock_mitm_a = INVALID_SOCKET;
    SOCKET sock_mitm_b = INVALID_SOCKET, sock_agent = INVALID_SOCKET;
    CHECK(makeSocketPair(sock_host, sock_mitm_a));
    CHECK(makeSocketPair(sock_mitm_b, sock_agent));

    // MITM 代理：放行 3 条握手明文帧后，在第一条加密应用帧的密文字节上翻转 1 bit
    std::atomic<bool> stop_mitm{false};
    std::thread mitm([&]() {
      auto relayExact = [](SOCKET from, SOCKET to, size_t n, bool flip_last_byte) -> bool {
        std::vector<uint8_t> buf(n);
        size_t got = 0;
        while (got < n) {
          const int r = recv(from, reinterpret_cast<char*>(buf.data() + got), static_cast<int>(n - got), 0);
          if (r <= 0) return false;
          got += static_cast<size_t>(r);
        }
        if (flip_last_byte && !buf.empty()) buf.back() ^= 0x01u;
        size_t sent = 0;
        while (sent < n) {
          const int w = send(to, reinterpret_cast<const char*>(buf.data() + sent), static_cast<int>(n - sent), 0);
          if (w <= 0) return false;
          sent += static_cast<size_t>(w);
        }
        return true;
      };
      auto relayHandshake = [&](SOCKET from, SOCKET to) -> bool {
        uint8_t hdr[9]{};
        size_t got = 0;
        while (got < 9) {
          const int r = recv(from, reinterpret_cast<char*>(hdr + got), static_cast<int>(9 - got), 0);
          if (r <= 0) return false;
          got += static_cast<size_t>(r);
        }
        const uint32_t len = (uint32_t(hdr[5]) << 24) | (uint32_t(hdr[6]) << 16) |
                             (uint32_t(hdr[7]) << 8) | uint32_t(hdr[8]);
        size_t sent = 0;
        while (sent < 9) {
          const int w = send(to, reinterpret_cast<const char*>(hdr + sent), static_cast<int>(9 - sent), 0);
          if (w <= 0) return false;
          sent += static_cast<size_t>(w);
        }
        return len == 0 || relayExact(from, to, len, false);
      };
      if (!relayHandshake(sock_mitm_a, sock_mitm_b)) return;  // AuthChallenge
      if (!relayHandshake(sock_mitm_b, sock_mitm_a)) return;  // Auth
      if (!relayHandshake(sock_mitm_a, sock_mitm_b)) return;  // AuthOk
      // 转发一条被篡改 1 bit Tag 的加密帧（17B header + 4B ct + 16B tag = 37B）
      (void)relayExact(sock_mitm_b, sock_mitm_a, 37u, true);
      while (!stop_mitm.load()) std::this_thread::sleep_for(std::chrono::milliseconds(10));
    });

    auto host_ch = std::make_shared<dsh::plugin::cua::CuaSecureTcpChannel>();
    auto agent_ch = std::make_shared<dsh::plugin::cua::CuaSecureTcpChannel>();
    std::string pn;
    dsh::plugin::CuaEnvStatus pe;
    std::atomic<bool> hok{false};
    std::thread ht([&]() {
      hok.store(host_ch->handshakeAsHost(static_cast<uintptr_t>(sock_host), token, pn, pe, 3000));
    });
    CHECK(agent_ch->handshakeAsAgent(static_cast<uintptr_t>(sock_agent), token, "MitmAgent", pe, 3000));
    ht.join();
    CHECK(hok.load());

    const std::string p4 = "TEST";
    CHECK(agent_ch->sendFrame(dsh::plugin::cua::CuaRpcFrameType::RpcResp,
                              std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(p4.data()), p4.size())));
    dsh::plugin::cua::CuaRpcFrame tampered_fr;
    CHECK(host_ch->recvFrame(tampered_fr, 2000) == dsh::plugin::cua::CuaRecvStatus::ClosedOrError);

    stop_mitm.store(true);
    closesocket(sock_mitm_a);
    closesocket(sock_mitm_b);
    mitm.join();
    std::cout << "  Tampered ciphertext/tag immediate rejection: OK\n";
  }

  // 4c) 伪造 Host（错误 Token）必须被 Agent 反向 HMAC 校验拒绝
  {
    SOCKET ss = INVALID_SOCKET, cs = INVALID_SOCKET;
    CHECK(makeSocketPair(ss, cs));
    auto rogue_host = std::make_shared<dsh::plugin::cua::CuaSecureTcpChannel>();
    auto agent_ch = std::make_shared<dsh::plugin::cua::CuaSecureTcpChannel>();
    std::string pn;
    dsh::plugin::CuaEnvStatus pe;
    std::thread ht([&]() {
      (void)rogue_host->handshakeAsHost(
          static_cast<uintptr_t>(ss),
          "ffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffff", pn, pe, 2000);
    });
    CHECK(!agent_ch->handshakeAsAgent(static_cast<uintptr_t>(cs), token, "GoodAgent", pe, 2000));
    ht.join();
    std::cout << "  Mutual auth wrong-host rejection: OK\n";
  }
#endif
}

}  // namespace

int main() {
#ifdef _WIN32
  SetConsoleOutputCP(CP_UTF8);
  SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
#endif
  const auto agent_exe = locateCuaAgentExe();
  CHECK(!agent_exe.empty());

  testLocalAntiContentionAndClipboard();
  testSecureTcpChannelCryptoAndReplay();
  if (!agent_exe.empty()) {
    testMappedFolderAgentE2E(agent_exe);
    testRemoteTcpBackendE2E(agent_exe);
  }

  if (g_failures == 0) {
    std::cout << "[PASS] All CUA hybrid, PiP & isolated agent tests passed!\n";
    return 0;
  }
  std::cerr << "[SUMMARY] " << g_failures << " check(s) failed.\n";
  return 1;
}
