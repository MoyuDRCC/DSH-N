#include "agent/agent_loop.h"
#include "agent/interaction.h"
#include "agent/session_manager.h"
#include "agent/surface.h"
#include "base/crypto.h"
#include "base/utf.h"
#include "compat/attachments.h"
#include "compat/config_store.h"
#include "compat/credentials.h"
#include "compat/session_store.h"
#include "exec/tools/builtin_tools.h"
#include "exec/world/local_world.h"
#include "exec/world/world_registry.h"
#include "llm/provider.h"
#include "net/http_transport.h"
#include "plugin/desktop/cua/cua_backend.h"
#include "plugin/desktop/desktop_builtins.h"
#include "plugin/plugin_manager.h"
#include "plugin/services/cua_service.h"

#ifdef _WIN32
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  include <windows.h>
#  include <psapi.h>
#endif

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <numeric>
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
           ("dsh_cua_t_" + dsh::crypto::randomUuidV4().substr(0, 8));
    std::filesystem::create_directories(path);
  }
  ~TempDir() {
    std::error_code ec;
    std::filesystem::remove_all(path, ec);
  }
};

// 可编程的用户交互门禁桩：用于精准验证三种授权选项与弹窗次数
class MockInteractionGate final : public dsh::agent::IUserInteractionGate {
public:
  std::string reply_label;
  bool cancel_next = false;
  int ask_count = 0;
  int first_use_count = 0;
  std::vector<dsh::agent::UserQuestionItem> last_questions;

  dsh::agent::UserQuestionResponse askQuestions(
      std::string_view /*session_id*/,
      std::string_view call_id,
      const std::vector<dsh::agent::UserQuestionItem>& questions,
      std::stop_token /*stop*/) override {
    if (questions.size() == 1 && call_id.empty() && dsh::agent::isCuaFirstUseQuestionItem(questions[0])) {
      ++first_use_count;
      dsh::agent::UserQuestionResponse r;
      r.dismissed_by_user = true;
      r.answers.push_back({std::string(dsh::agent::kCuaFirstUseAck)});
      return r;
    }
    ++ask_count;
    last_questions = questions;
    dsh::agent::UserQuestionResponse r;
    r.dismissed_by_user = true;
    if (cancel_next) {
      r.cancelled = true;
      return r;
    }
    r.answers.push_back({reply_label});
    return r;
  }
};

struct CuaTestHarness {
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

  explicit CuaTestHarness(bool load_real_user_providers = false) {
    session_store = std::make_shared<dsh::compat::SessionStore>(tmp.path / "sessions");
    att_store = std::make_shared<dsh::compat::AttachmentStore>(tmp.path);

    if (load_real_user_providers) {
      const char* up = std::getenv("USERPROFILE");
      const std::filesystem::path real_home =
          up ? (std::filesystem::path(up) / ".dsh") : tmp.path;
      cred_store = std::make_shared<dsh::compat::CredentialStore>(real_home);
      providers = std::make_shared<dsh::llm::ProviderRegistry>(http, cred_store);
      dsh::compat::ConfigStore cfg_store(real_home);
      auto cfg_res = cfg_store.load();
      if (cfg_res) providers->loadFromConfig(cfg_res.value());
    } else {
      cred_store = std::make_shared<dsh::compat::CredentialStore>(tmp.path);
      providers = std::make_shared<dsh::llm::ProviderRegistry>(http, cred_store);
    }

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

  ~CuaTestHarness() {
    if (plugin_mgr) plugin_mgr->shutdownAll();
  }

  dsh::agent::ToolExecutionContext makeCtx(std::string_view sid,
                                           dsh::agent::IUserInteractionGate* gate,
                                           int delegation_depth = 0) {
    dsh::agent::ToolExecutionContext ctx;
    ctx.session_id = std::string(sid);
    ctx.workspace_root = dsh::utf::wideToUtf8(ws_dir.wstring());
    ctx.call_id = "call-" + dsh::crypto::randomUuidV4().substr(0, 6);
    ctx.delegation_depth = delegation_depth;
    ctx.dsh_home = tmp.path;
    ctx.attachments = att_store;
    ctx.interaction = gate;
    ctx.model_supports_images = true;
    ctx.for_program = true;
    return ctx;
  }

  dsh::agent::ToolResult callCua(const nlohmann::json& args,
                                 std::string_view sid,
                                 dsh::agent::IUserInteractionGate* gate,
                                 int delegation_depth = 0) {
    auto tool = tools->find("computer_use");
    CHECK(tool != nullptr);
    if (!tool) return {"TOOL_MISSING", true};
    auto ctx = makeCtx(sid, gate, delegation_depth);
    return tool->execute(args, ctx);
  }
};

std::string currentExeName() {
#ifdef _WIN32
  wchar_t buf[MAX_PATH]{};
  DWORD len = GetModuleFileNameW(nullptr, buf, MAX_PATH);
  if (len > 0) return std::filesystem::path(buf).filename().string();
#endif
  return "dsh_cua_tests.exe";
}

// 1) 验证插件激活、能力探测、应用发现与本进程自保护
void testCapabilitiesAndSelfGuard() {
  std::cout << "[TEST 1] Capabilities, discovery & self-protection...\n";
  CuaTestHarness h;
  CHECK(h.plugin_mgr->setPluginEnabled("computer-use", true).ok());

  auto tool = h.tools->find("computer_use");
  CHECK(tool != nullptr);
  CHECK(!tool->promptGuidance().empty());

  MockInteractionGate gate;
  auto cap_res = h.callCua({{"action", "get_capabilities"}}, "s1", &gate);
  CHECK(!cap_res.is_error);
  CHECK(cap_res.program_value.has_value());
  const auto cap = nlohmann::json::parse(cap_res.output);
  CHECK(cap.value("desktop_interactive", false));
  CHECK(cap.value("uia_available", false));
  CHECK(cap.contains("virtual_screen") && cap["virtual_screen"].value("width", 0) > 0);
  CHECK(cap.contains("virtual_screen") && cap["virtual_screen"].value("height", 0) > 0);
  CHECK(cap.contains("virtual_screen") && cap["virtual_screen"].value("monitors", 0) >= 1);
  // 全部 26 个动作始终暴露；block_system_input 只隐藏显式 Level 1 的 use_system_input 选项，scroll 始终可用
  CHECK(cap.value("backgroundInput", false));
  CHECK(cap.value("systemInput", false));
  CHECK(tool->promptGuidance().find("You can request system input.") != std::string::npos);
  {
    const auto sc_default = tool->schema().input_schema;
    CHECK(sc_default["properties"]["action"]["enum"].size() == 26);
    CHECK(sc_default["properties"].contains("use_system_input"));
  }
  // 缺省不阻止系统输入请求，且 requireSystemInputApproval 仍默认开启
  const auto cua_info = h.plugin_mgr->getPluginInfo("computer-use");
  CHECK(cua_info.has_value());
  if (cua_info) {
    auto schema_default = [&](const char* key) -> nlohmann::json {
      for (const auto& field : cua_info->manifest.config_schema) {
        if (field.key == key) return field.default_value;
      }
      return nlohmann::json();
    };
    CHECK(schema_default("block_system_input") == false);
    CHECK(schema_default("requireSystemInputApproval") == true);
  }
  // 显式 block_system_input=true 仍隐藏 use_system_input 并拒绝系统输入请求
  CHECK(h.plugin_mgr->updatePluginConfig("computer-use", {{"block_system_input", true}}).ok());
  {
    const auto sc_blocked = tool->schema().input_schema;
    CHECK(sc_blocked["properties"]["action"]["enum"].size() == 26);
    CHECK(!sc_blocked["properties"].contains("use_system_input"));
    CHECK(tool->promptGuidance().find("You can request system input.") == std::string::npos);
    auto blocked = h.callCua(
        {{"action", "send_key_event"}, {"key", "Shift"}, {"direction", "down"}, {"use_system_input", true}},
        "s1", &gate);
    CHECK(blocked.is_error && blocked.output.find("SYSTEM_INPUT_BLOCKED") != std::string::npos);
    CHECK(gate.ask_count == 0);
  }

  // 验证 find_apps（精确路径搜索与 AMBIGUOUS_APP 超限保护）与 get_action_schema
  {
    auto fa_exe = h.callCua({{"action", "find_apps"}, {"query", "C:\\Windows\\System32\\charmap.exe"}}, "s1", &gate);
    CHECK(!fa_exe.is_error);
    if (!fa_exe.is_error) {
      const auto fj = nlohmann::json::parse(fa_exe.output);
      CHECK(fj.value("count", 0) >= 1);
    }
    auto fa_ambig = h.callCua({{"action", "find_apps"}, {"query", "a"}, {"max_matches", 1}}, "s1", &gate);
    CHECK(fa_ambig.is_error && fa_ambig.output.find("AMBIGUOUS_APP") != std::string::npos);

    auto sc_scroll = h.callCua({{"action", "get_action_schema"}, {"uia_action", "Scroll.Scroll"}}, "s1", &gate);
    CHECK(!sc_scroll.is_error && sc_scroll.output.find("horizontal") != std::string::npos);
    auto sc_bad = h.callCua({{"action", "get_action_schema"}, {"uia_action", "NoSuch.Pattern"}}, "s1", &gate);
    CHECK(sc_bad.is_error && sc_bad.output.find("UNSUPPORTED_ACTION") != std::string::npos);
  }
  std::cout << "  env: wgc=" << cap.value("wgc_available", false)
            << " uia=" << cap.value("uia_available", false)
            << " desk=" << cap["virtual_screen"].value("width", 0) << "x"
            << cap["virtual_screen"].value("height", 0)
            << " monitors=" << cap["virtual_screen"].value("monitors", 0) << "\n";

  // list_apps 绝不包含当前测试进程自身
  auto apps_res = h.callCua({{"action", "list_apps"}}, "s1", &gate);
  CHECK(!apps_res.is_error);
  const auto apps = nlohmann::json::parse(apps_res.output);
  CHECK(apps.contains("apps") && apps["apps"].is_array() && !apps["apps"].empty());
  const std::string self_exe = currentExeName();
  for (const auto& a : apps["apps"]) {
    const std::string ex = a.value("exe_path", std::string{});
    CHECK(ex.find(self_exe) == std::string::npos);
  }

  // 尝试操控自身进程必须被 SELF_CONTROL_FORBIDDEN 硬拦截
  auto self_res = h.callCua({{"action", "get_app"}, {"selector", self_exe}}, "s1", &gate);
  CHECK(self_res.is_error);
  CHECK(self_res.output.find("SELF_CONTROL_FORBIDDEN") != std::string::npos);
  CHECK(gate.ask_count == 0);
}

// 2) 验证逐应用授权状态机（拒绝/单应用允许）、撤销与子代理拦截
void testConsentModesAndSessionGrants() {
  std::cout << "[TEST 2] Consent state machine & subagent guard...\n";
  CuaTestHarness h;
  CHECK(h.plugin_mgr->setPluginEnabled("computer-use", true).ok());
  auto svc = h.plugin_mgr->services().get<dsh::plugin::CuaAccessService>();
  CHECK(svc != nullptr);

  // 选取两个真实存在的桌面应用（从 list_apps 选前两个非空 selector，确保环境无关）
  MockInteractionGate gate;
  auto apps_res = h.callCua({{"action", "list_apps"}}, "s-consent", &gate);
  CHECK(!apps_res.is_error);
  const auto apps = nlohmann::json::parse(apps_res.output)["apps"];
  CHECK(apps.size() >= 2);
  if (apps.size() < 2) return;

  const auto pickSelector = [](const nlohmann::json& a) -> std::string {
    if (!a.value("selector", std::string{}).empty()) return a["selector"].get<std::string>();
    if (!a.value("aumid", std::string{}).empty()) return a["aumid"].get<std::string>();
    if (!a.value("exe_path", std::string{}).empty()) return a["exe_path"].get<std::string>();
    return a.value("name", std::string{});
  };
  const std::string app1_sel = pickSelector(apps[0]);
  const std::string app1_id = apps[0].value("app_id", std::string{});
  const std::string app1_name = apps[0].value("name", std::string{});
  const std::string app2_sel = pickSelector(apps[1]);
  std::cout << "  app1=" << app1_name << " | app2=" << apps[1].value("name", std::string{}) << "\n";

  // 2a) 子智能体不允许直接弹应用授权卡
  auto sub_res = h.callCua({{"action", "get_app"}, {"selector", app1_sel}}, "s-sub", &gate, 1);
  CHECK(sub_res.is_error && sub_res.output.find("APP_APPROVAL_UNAVAILABLE") != std::string::npos);
  CHECK(gate.ask_count == 0);

  // 2b) 普通拒绝不记录：再次访问会重新询问，也不产生会话拒绝行
  gate.reply_label = "拒绝";
  auto deny1 = h.callCua({{"action", "get_app"}, {"selector", app1_sel}}, "s-deny", &gate);
  CHECK(deny1.is_error && deny1.output.find("APP_ACCESS_DENIED") != std::string::npos);
  CHECK(gate.ask_count == 1);
  CHECK(gate.last_questions.size() == 1 && gate.last_questions[0].options.size() == 4);

  auto deny2 = h.callCua({{"action", "get_app"}, {"selector", app1_sel}}, "s-deny", &gate);
  CHECK(deny2.is_error && deny2.output.find("APP_ACCESS_DENIED") != std::string::npos);
  CHECK(gate.ask_count == 2);

  auto rows_deny = svc->listSessionDecisions("s-deny");
  CHECK(rows_deny.empty());

  // 2c) 用户选择「允许此应用（本次会话）」-> 颁发 handle -> revokeApp 立即失效
  gate.reply_label = "允许此应用（本次会话）";
  auto allow1 = h.callCua({{"action", "get_app"}, {"selector", app1_sel}}, "s-deny", &gate);
  CHECK(!allow1.is_error);
  CHECK(gate.ask_count == 3);
  const std::string handle1 = nlohmann::json::parse(allow1.output).value("app_handle", std::string{});
  CHECK(!handle1.empty());
  auto rows_allow = svc->listSessionDecisions("s-deny");
  CHECK(rows_allow.size() == 1 && rows_allow[0].state == dsh::plugin::CuaAppDecisionState::Allowed);

  svc->revokeApp("s-deny", app1_id);
  auto after_revoke = h.callCua({{"action", "list_windows"}, {"app_handle", handle1}}, "s-deny", &gate);
  CHECK(after_revoke.is_error && after_revoke.output.find("APP_ACCESS_DENIED") != std::string::npos);
}

// 在 UIA 树文本中查找匹配指定角色与关键词的元素 ID
std::string findTreeElementByRole(const std::string& tree_text,
                                  std::string_view role_prefix,
                                  std::initializer_list<std::string_view> hints = {}) {
  std::istringstream iss(tree_text);
  std::string line;
  while (std::getline(iss, line)) {
    const size_t lb = line.find("[e");
    if (lb == std::string::npos) continue;
    const size_t rb = line.find(']', lb);
    if (rb == std::string::npos) continue;
    if (!role_prefix.empty() && line.find(role_prefix) == std::string::npos) continue;
    if (hints.size() == 0) return line.substr(lb + 1, rb - lb - 1);
    for (auto tok : hints) {
      if (line.find(tok) != std::string::npos) {
        return line.substr(lb + 1, rb - lb - 1);
      }
    }
  }
  return {};
}

// 3) 实机 Win32 应用（charmap.exe）端到端：启动 -> 窗口枚举 -> 激活 -> UIA 树 -> set_value / list_actions / invoke -> 截图 -> 键鼠与按住释放
void testRealDesktopWin32UiaWgcAndInput(const std::filesystem::path& save_shot_path) {
  std::cout << "[TEST 3] Real Win32 App charmap.exe (UIA + Capture + Input + HeldKeys)...\n";
  CuaTestHarness h;
  CHECK(h.plugin_mgr->setPluginEnabled("computer-use", true).ok());

  MockInteractionGate gate;
  gate.reply_label = "允许此应用（本次会话）";
  const std::string target_exe = "C:\\Windows\\System32\\charmap.exe";

  auto app_res = h.callCua({{"action", "get_app"}, {"selector", target_exe}}, "s-win32", &gate);
  if (app_res.is_error) std::cerr << "  get_app failed: " << app_res.output << "\n";
  CHECK(!app_res.is_error);
  if (app_res.is_error) return;
  gate.ask_count = 0;
  const std::string handle = nlohmann::json::parse(app_res.output).value("app_handle", std::string{});

  auto lw_res = h.callCua({{"action", "list_windows"}, {"app_handle", handle}}, "s-win32", &gate);
  CHECK(!lw_res.is_error);
  auto wins = nlohmann::json::parse(lw_res.output)["windows"];
  if (wins.empty()) {
    auto launch_res = h.callCua({{"action", "launch_app"}, {"app_handle", handle}}, "s-win32", &gate);
    if (launch_res.is_error) std::cerr << "  launch_app failed: " << launch_res.output << "\n";
    CHECK(!launch_res.is_error);
    lw_res = h.callCua({{"action", "list_windows"}, {"app_handle", handle}}, "s-win32", &gate);
    CHECK(!lw_res.is_error);
    wins = nlohmann::json::parse(lw_res.output)["windows"];
  }
  std::cout << "  charmap windows found: " << wins.size() << "\n";
  CHECK(!wins.empty());
  if (wins.empty()) return;

  const std::string wid = wins[0].value("window_id", std::string{});
  const uint64_t hwnd_val = std::stoull(wid, nullptr, 0);

  // 确保测试结束时关闭测试目标窗口
  struct WinCloser {
    uint64_t hv;
    ~WinCloser() {
#ifdef _WIN32
      if (hv != 0) PostMessageW(reinterpret_cast<HWND>(static_cast<uintptr_t>(hv)), WM_CLOSE, 0, 0);
#endif
    }
  } closer{hwnd_val};

  auto act_res = h.callCua({{"action", "activate"}, {"app_handle", handle}, {"window_id", wid}}, "s-win32", &gate);
  const bool activated = !act_res.is_error;
  if (!activated) {
    // 非活跃隔离测试桌面（如 exebox）无前景锁时，activate 必须 fail-closed 返回 FOREGROUND_DENIED
    std::cout << "  activate returned expected non-active-desktop guard: " << act_res.output << "\n";
    CHECK(act_res.output.find("FOREGROUND_DENIED") != std::string::npos);
  }
  std::this_thread::sleep_for(std::chrono::milliseconds(200));

  // 读取 UIA 语义树
  auto st_res = h.callCua({{"action", "get_state"}, {"app_handle", handle}, {"window_id", wid}, {"details", true}},
                          "s-win32", &gate);
  if (st_res.is_error) std::cerr << "  get_state failed: " << st_res.output << "\n";
  CHECK(!st_res.is_error);
  if (st_res.is_error) return;
  CHECK(st_res.program_value.has_value());
  const std::string snap_id = st_res.program_value->value("snapshot_id", std::string{});
  const int el_count = st_res.program_value->value("element_count", 0);
  const std::string tree = st_res.program_value->value("tree", std::string{});
  std::cout << "  UIA snapshot=" << snap_id << " elements=" << el_count << "\n";
  CHECK(!snap_id.empty() && el_count > 5);

  // 通过 UIA set_value 向「要复制的字符」Edit 控件写入文本并复核回读
  const std::string edit_id = findTreeElementByRole(tree, "Edit", {"要复制", "Characters to copy", "copy"});
  const std::string edit_fallback = edit_id.empty() ? findTreeElementByRole(tree, "Edit") : edit_id;
  std::cout << "  edit_id=" << edit_fallback << "\n";
  CHECK(!edit_fallback.empty());
  if (!edit_fallback.empty()) {
    auto set_res = h.callCua({{"action", "set_value"},
                              {"app_handle", handle},
                              {"window_id", wid},
                              {"snapshot_id", snap_id},
                              {"element_id", edit_fallback},
                              {"value", "DSH-CUA-OK"}},
                             "s-win32", &gate);
    if (set_res.is_error) std::cerr << "  set_value failed: " << set_res.output << "\n";
    CHECK(!set_res.is_error);

    auto st2 = h.callCua({{"action", "get_state"}, {"app_handle", handle}, {"window_id", wid}, {"details", true}},
                         "s-win32", &gate);
    const std::string tree2 = st2.program_value->value("tree", std::string{});
    CHECK(tree2.find("DSH-CUA-OK") != std::string::npos);
    std::cout << "  UIA set_value verified: DSH-CUA-OK present in tree\n";
  }

  // 验证 list_actions 与 checkbox toggle / button invoke
  const std::string chk_id = findTreeElementByRole(tree, "CheckBox");
  const std::string btn_id = findTreeElementByRole(tree, "Button", {"复制", "Copy", "选择", "Select"});
  std::cout << "  chk_id=" << chk_id << " btn_id=" << btn_id << "\n";
  if (!btn_id.empty()) {
    auto la = h.callCua({{"action", "list_actions"}, {"snapshot_id", snap_id}, {"element_id", btn_id}},
                        "s-win32", &gate);
    CHECK(!la.is_error);
    std::cout << "  button actions: " << la.output << "\n";
  }
  if (!chk_id.empty()) {
    auto pa = h.callCua({{"action", "perform_action"},
                         {"snapshot_id", snap_id},
                         {"element_id", chk_id},
                         {"uia_action", "toggle"}},
                        "s-win32", &gate);
    if (pa.is_error) std::cerr << "  toggle failed: " << pa.output << "\n";
    CHECK(!pa.is_error);
    std::this_thread::sleep_for(std::chrono::milliseconds(150));
  }

  // 验证 get_state(show_diff=true) 增量 Diff：先吸收上一步 toggle 变化，再连续读取确认无变化紧凑输出，修改 Edit 文本后产出 [~] 变更行与有效 eK
  {
    auto diff_after_toggle = h.callCua(
        {{"action", "get_state"}, {"app_handle", handle}, {"window_id", wid}, {"show_diff", true}},
        "s-win32", &gate);
    CHECK(!diff_after_toggle.is_error);
    auto diff_same = h.callCua(
        {{"action", "get_state"}, {"app_handle", handle}, {"window_id", wid}, {"show_diff", true}},
        "s-win32", &gate);
    CHECK(!diff_same.is_error);
    if (!diff_same.is_error && diff_same.program_value) {
      CHECK(diff_same.program_value->value("diff_applied", false) == true);
      CHECK(diff_same.output.find("No UI changes") != std::string::npos);
    }
    if (!edit_id.empty()) {
      auto sv_diff = h.callCua(
          {{"action", "set_value"}, {"app_handle", handle}, {"window_id", wid},
           {"snapshot_id", diff_same.program_value ? diff_same.program_value->value("snapshot_id", std::string{}) : snap_id},
           {"element_id", edit_id}, {"value", "DIFF-DELTA-99"}},
          "s-win32", &gate);
      CHECK(!sv_diff.is_error);
      auto diff_chg = h.callCua(
          {{"action", "get_state"}, {"app_handle", handle}, {"window_id", wid}, {"show_diff", true}},
          "s-win32", &gate);
      CHECK(!diff_chg.is_error);
      if (!diff_chg.is_error && diff_chg.program_value) {
        CHECK(diff_chg.program_value->value("diff_applied", false) == true);
        CHECK(diff_chg.output.find("[~]") != std::string::npos);
        CHECK(diff_chg.output.find("DIFF-DELTA-99") != std::string::npos);
      }
    }
  }

  // 验证过期 snapshot_id 被拒绝
  auto stale = h.callCua(
      {{"action", "invoke"}, {"app_handle", handle}, {"window_id", wid}, {"snapshot_id", "snap-bogus"}, {"element_id", "e1"}},
      "s-win32", &gate);
  CHECK(stale.is_error && stale.output.find("STALE_SNAPSHOT") != std::string::npos);

  // 验证不支持视觉输入模型时明确拦截 screenshot
  {
    auto tool = h.tools->find("computer_use");
    auto ctx_no_img = h.makeCtx("s-win32", &gate);
    ctx_no_img.model_supports_images = false;
    auto no_img_res = tool->execute({{"action", "screenshot"}, {"app_handle", handle}, {"window_id", wid}}, ctx_no_img);
    CHECK(no_img_res.is_error && no_img_res.output.find("MODEL_DOES_NOT_SUPPORT_IMAGES") != std::string::npos);
  }

  // 实机单窗口截图（WGC 优先，必要时回退 PrintWindow）并校验归一化图像与附件落盘
  auto shot_res = h.callCua({{"action", "screenshot"}, {"app_handle", handle}, {"window_id", wid}}, "s-win32", &gate);
  if (shot_res.is_error) std::cerr << "  screenshot failed: " << shot_res.output << "\n";
  CHECK(!shot_res.is_error);
  if (!shot_res.is_error) {
    CHECK(shot_res.meta.has_value() && (*shot_res.meta)["cardType"] == "computer_use_screenshot");
    const std::string method = shot_res.meta->value("captureMethod", std::string{});
    const int sw = shot_res.meta->value("width", 0);
    const int sh = shot_res.meta->value("height", 0);
    std::cout << "  screenshot: method=" << method << " size=" << sw << "x" << sh << "\n";
    CHECK(sw > 0 && sh > 0);
    CHECK(method == "wgc" || method == "print_window" || method == "bitblt");
    CHECK(!shot_res.extra_blocks.empty() && !shot_res.extra_blocks[0].image_hash.empty());

    if (!save_shot_path.empty() && !shot_res.extra_blocks.empty()) {
      auto bytes = h.att_store->getBytes(shot_res.extra_blocks[0].image_hash);
      if (bytes) {
        std::ofstream ofs(save_shot_path, std::ios::binary);
        ofs.write(reinterpret_cast<const char*>(bytes->data()), static_cast<std::streamsize>(bytes->size()));
        std::cout << "  saved screenshot -> " << save_shot_path.string() << " (" << bytes->size() << " bytes)\n";
      }
    }
  }

  // 显式 screenshotTarget 必须把长边与编码后字节数收敛到配置上限，清除配置后恢复默认归一化
  {
    nlohmann::json target_cfg = nlohmann::json::object();
    target_cfg["screenshotTarget"] = {{"longEdge", 64}, {"maxBytes", 16384}};
    CHECK(h.plugin_mgr->updatePluginConfig("computer-use", target_cfg).ok());
    auto small_shot = h.callCua({{"action", "screenshot"}, {"app_handle", handle}, {"window_id", wid}}, "s-win32", &gate);
    CHECK(!small_shot.is_error);
    if (!small_shot.is_error) {
      const int tw = small_shot.meta ? small_shot.meta->value("width", 0) : 0;
      const int th = small_shot.meta ? small_shot.meta->value("height", 0) : 0;
      CHECK(tw > 0 && th > 0 && std::max(tw, th) <= 64);
      CHECK(!small_shot.extra_blocks.empty());
      if (!small_shot.extra_blocks.empty()) {
        auto small_bytes = h.att_store->getBytes(small_shot.extra_blocks[0].image_hash);
        CHECK(small_bytes && small_bytes->size() <= 16384);
      }
    }
    nlohmann::json reset_cfg = nlohmann::json::object();
    reset_cfg["screenshotTarget"] = nullptr;
    CHECK(h.plugin_mgr->updatePluginConfig("computer-use", reset_cfg).ok());
  }

  // maxClipboardBytes 同时约束 paste 载荷自身；超限必须在改写剪贴板之前返回 CLIPBOARD_LIMIT
  {
    dsh::plugin::cua::ScopedClipboardPreserver guard(false, 0, {}, 1024);
    const std::string oversized(600, 'a');  // UTF-16 含 NUL 共 1202 字节
    auto limit = guard.writePayload(oversized, false);
    CHECK(!limit && limit.error().code == "CLIPBOARD_LIMIT");
    std::string cjk;
    for (int i = 0; i < 300; ++i) cjk += "\xE4\xB8\xAD";  // 300 个 UTF-8 汉字：UTF-16 载荷 602 字节，CF_HTML 载荷超 1024
    auto html_limit = guard.writePayload(cjk, true);
    CHECK(!html_limit && html_limit.error().code == "CLIPBOARD_LIMIT");
  }

  // 本段判定受真实桌面输入影响：最近活动窗口会因外部输入产生 deferred 通知，inputGap 等待期内出新输入会判 USER_ACTIVE。
  // 为免桌面活动造成时序抖动，本段关闭最近活动观察并把系统输入的 inputGap 阈值收窄，段末恢复默认。
  {
    nlohmann::json quiesce = nlohmann::json::object();
    quiesce["recentActivityWindowMs"] = "off";
    quiesce["inputGap"] = {{"useSystemInput", {{"quietForMs", 50}, {"maxWaitMs", 150}}}};
    quiesce["block_system_input"] = true;
    CHECK(h.plugin_mgr->updatePluginConfig("computer-use", quiesce).ok());
  }

  // 显式 block_system_input=true 时：
  // 1) Level 4 后台窗口消息（mouse_move / send_key_event / release_held_inputs）放行且不弹窗、不移动物理指针
  auto bg_move = h.callCua(
      {{"action", "mouse_move"}, {"app_handle", handle}, {"window_id", wid}, {"x", 500}, {"y", 500}, {"relative", true}},
      "s-win32", &gate);
  if (bg_move.is_error) std::cerr << "  bg mouse_move failed: " << bg_move.output << "\n";
  CHECK(!bg_move.is_error);
  if (!bg_move.is_error) {
    const auto mj = nlohmann::json::parse(bg_move.output);
    CHECK(mj.value("hover_route", std::string{}) == "window-message");
    CHECK(mj.value("system_pointer_moved", true) == false);
    CHECK(mj.contains("foregroundChanged"));
  }
  CHECK(gate.ask_count == 0);

  auto bg_hold = h.callCua(
      {{"action", "send_key_event"}, {"app_handle", handle}, {"window_id", wid}, {"key", "Shift"}, {"direction", "down"}},
      "s-win32", &gate);
  if (bg_hold.is_error) std::cerr << "  bg send_key_event failed: " << bg_hold.output << "\n";
  CHECK(!bg_hold.is_error);
  if (!bg_hold.is_error) {
    CHECK(!bg_hold.deferred_messages.empty() &&
          bg_hold.deferred_messages[0].content[0].text.find("<system-reminder>") != std::string::npos);
    auto bg_rel = h.callCua({{"action", "release_held_inputs"}}, "s-win32", &gate);
    CHECK(!bg_rel.is_error);
    CHECK(nlohmann::json::parse(bg_rel.output).value("released", 0) == 1);
    CHECK(bg_rel.deferred_messages.empty());
  }

  // hold_ms 超过 max_click_hold_ms 必须明确返回 INVALID_ARGUMENT 而非静默截断
  auto bad_hold = h.callCua(
      {{"action", "click"}, {"app_handle", handle}, {"window_id", wid},
       {"x", 500}, {"y", 500}, {"relative", true}, {"hold_ms", 99999}},
      "s-win32", &gate);
  CHECK(bad_hold.is_error && bad_hold.output.find("INVALID_ARGUMENT") != std::string::npos);

  // 2) 显式 Level 1 系统键鼠（use_system_input=true）必须被 block_system_input=true 拦截；scroll 始终使用系统指针且不单独申请审批
  auto blocked_sys = h.callCua(
      {{"action", "send_key_event"}, {"app_handle", handle}, {"window_id", wid},
       {"key", "Shift"}, {"direction", "down"}, {"use_system_input", true}},
      "s-win32", &gate);
  CHECK(blocked_sys.is_error && blocked_sys.output.find("SYSTEM_INPUT_BLOCKED") != std::string::npos);
  auto allowed_scroll = h.callCua(
      {{"action", "scroll"}, {"app_handle", handle}, {"window_id", wid}, {"x", 500}, {"y", 500}, {"relative", true}},
      "s-win32", &gate);
  CHECK(allowed_scroll.output.find("SYSTEM_INPUT_BLOCKED") == std::string::npos);
  CHECK(gate.ask_count == 0);

  // 允许系统键鼠输入（block_system_input=false）后：先验证拒绝系统键鼠二次审批返回 SYSTEM_INPUT_DENIED
  CHECK(h.plugin_mgr->updatePluginConfig("computer-use", {{"block_system_input", false}}).ok());
  {
    MockInteractionGate deny_gate;
    deny_gate.reply_label = "允许此应用（本次会话）";
    auto deny_app = h.callCua({{"action", "get_app"}, {"selector", target_exe}}, "s-win32-deny", &deny_gate);
    CHECK(!deny_app.is_error);
    if (!deny_app.is_error) {
      const std::string deny_handle = nlohmann::json::parse(deny_app.output).value("app_handle", std::string{});
      deny_gate.reply_label = "拒绝 / Deny";
      deny_gate.ask_count = 0;
      auto denied_res = h.callCua(
          {{"action", "send_key_event"}, {"app_handle", deny_handle}, {"window_id", wid},
           {"key", "Shift"}, {"direction", "down"}, {"use_system_input", true}},
          "s-win32-deny", &deny_gate);
      CHECK(denied_res.is_error && denied_res.output.find("SYSTEM_INPUT_DENIED") != std::string::npos);
      CHECK(deny_gate.ask_count == 1);
    }
  }

  // 将 mock 回复切为「允许（本次会话）/ Allow for this session」放行 Level 1 系统键鼠二次审批，验证后续按住提醒/前景护栏逻辑
  gate.reply_label = "允许（本次会话）/ Allow for this session";
  auto hold_res = h.callCua(
      {{"action", "send_key_event"}, {"app_handle", handle}, {"window_id", wid},
       {"key", "Shift"}, {"direction", "down"}, {"use_system_input", true}},
      "s-win32", &gate);
  CHECK(gate.ask_count == 1);
  if (!hold_res.is_error) {
    CHECK(!hold_res.deferred_messages.empty() &&
          hold_res.deferred_messages[0].content[0].text.find("<system-reminder>") != std::string::npos);

    auto rel_res = h.callCua({{"action", "release_held_inputs"}}, "s-win32", &gate);
    CHECK(!rel_res.is_error);
    CHECK(nlohmann::json::parse(rel_res.output).value("released", 0) == 1);
    CHECK(rel_res.deferred_messages.empty());
  } else {
    CHECK(hold_res.output.find("SYSTEM_INPUT_APPROVED") != std::string::npos &&
          hold_res.output.find("FOREGROUND_DENIED") != std::string::npos);
    std::cout << "  foreground guard verified on non-active desktop: " << hold_res.output << "\n";
  }

  {
    nlohmann::json restore = nlohmann::json::object();
    restore["recentActivityWindowMs"] = nullptr;
    restore["inputGap"] = nullptr;
    CHECK(h.plugin_mgr->updatePluginConfig("computer-use", restore).ok());
  }
}

// 4) 使用本地已配置的真实模型 API 跑一次聊天区 AgentLoop 端到端桌面操控
void testLiveAgentE2E(const std::filesystem::path& save_shot_path) {
  std::cout << "[TEST 4] Live AgentLoop E2E with configured LLM API...\n";
  CuaTestHarness h(/*load_real_user_providers=*/true);
  CHECK(h.plugin_mgr->setPluginEnabled("computer-use", true).ok());
  // 默认开启逐应用授权模式，验证真实 AgentLoop 中的授权弹窗闭环
  const char* up = std::getenv("USERPROFILE");
  dsh::compat::ConfigStore cfg_store(up ? (std::filesystem::path(up) / ".dsh") : h.tmp.path);
  auto cfg_res = cfg_store.load();
  CHECK(cfg_res.ok());
  if (!cfg_res) return;
  const std::string provider = cfg_res->default_provider.empty() ? "k40" : cfg_res->default_provider;
  const std::string model = cfg_res->default_model.empty() ? "deepseek-v4.1-flash" : cfg_res->default_model;
  std::cout << "  Using provider=" << provider << " model=" << model << "\n";

  MockInteractionGate gate;
  gate.reply_label = "允许此应用（本次会话）";

  const std::string ws = dsh::utf::wideToUtf8(h.ws_dir.wstring());
  dsh::compat::SessionHeader hdr;
  hdr.id = "sess-cua-e2e";
  hdr.created_at_ms = 1000;
  hdr.cwd = ws;
  dsh::agent::AgentOptions opts;
  opts.selection = {provider, model, "off", 4096};
  opts.workspace_root = ws;
  // 本用例验证 CUA 自身授权弹窗闭环（非自动审查）：工具审批交由 CUA 同意门禁负责
  opts.approval_policy = "never";
  opts.max_steps_per_turn = 16;

  auto loop_res = h.session_mgr->createAndAttach(hdr, opts);
  CHECK(loop_res.ok());
  if (!loop_res) return;
  auto loop = loop_res.value();
  loop->setInteractionGate(&gate);

  loop->enqueueMessage(
      "请使用 computer_use 工具操作 Windows 字符映射表（路径 C:\\Windows\\System32\\charmap.exe）："
      "1) 调用 get_app 获取授权，如未运行则调用 launch_app 启动；"
      "2) 调用 get_state(details=true) 读取窗口 UI 树（无需等待前景激活）；"
      "3) 找到「复制字符」Edit 输入框并调用 set_value 填入 DSH-CUA-2026；"
      "4) 重新读取 UI 树确认文本已写入，并调用 screenshot 截取一张窗口截图；"
      "5) 最后简洁汇报写入结果与截屏状态。");
  auto turn_res = loop->runPendingTurns();
  if (!turn_res) {
    std::cerr << "  runPendingTurns failed: " << turn_res.error().code << " " << turn_res.error().message << "\n";
  }
  CHECK(turn_res.ok());

  int cua_calls = 0;
  bool used_set_value = false;
  bool took_screenshot = false;
  std::string last_shot_hash;
  std::string final_text;

  const auto msgs = dsh::agent::deriveMessages(loop->eventsSnapshot());
  for (const auto& m : msgs) {
    for (const auto& b : m.content) {
      if (b.type == dsh::llm::ContentBlock::Type::ToolCall && b.tool_name == "computer_use") {
        ++cua_calls;
        std::cout << "  [ToolCall #" << cua_calls << "] " << b.tool_arguments << "\n";
        if (b.tool_arguments.find("\"set_value\"") != std::string::npos) used_set_value = true;
        if (b.tool_arguments.find("\"screenshot\"") != std::string::npos) took_screenshot = true;
      } else if (m.role == dsh::llm::Message::Role::Tool && b.type == dsh::llm::ContentBlock::Type::Image) {
        last_shot_hash = b.image_hash;
      } else if (m.role == dsh::llm::Message::Role::Assistant && b.type == dsh::llm::ContentBlock::Type::Text &&
                 !b.text.empty()) {
        final_text = b.text;
      }
    }
  }

  std::cout << "  Consent prompts triggered: " << gate.ask_count << "\n";
  std::cout << "  Total computer_use calls: " << cua_calls
            << " (set_value=" << used_set_value << ", screenshot=" << took_screenshot << ")\n";
  std::cout << "  Final Assistant Answer:\n" << final_text << "\n";

  if (!save_shot_path.empty() && !last_shot_hash.empty()) {
    auto bytes = h.att_store->getBytes(last_shot_hash);
    if (bytes) {
      std::ofstream ofs(save_shot_path, std::ios::binary);
      ofs.write(reinterpret_cast<const char*>(bytes->data()), static_cast<std::streamsize>(bytes->size()));
      std::cout << "  Saved Agent screenshot -> " << save_shot_path.string() << "\n";
    }
  }

  CHECK(gate.ask_count == 1);
  CHECK(cua_calls >= 4);
  CHECK(used_set_value);
  CHECK(took_screenshot && !last_shot_hash.empty());
  CHECK(final_text.find("DSH-CUA-2026") != std::string::npos);

  // 关闭测试期间打开的字符映射表窗口
#ifdef _WIN32
  if (HWND cm = FindWindowW(nullptr, L"字符映射表")) PostMessageW(cm, WM_CLOSE, 0, 0);
  if (HWND cm2 = FindWindowW(nullptr, L"Character Map")) PostMessageW(cm2, WM_CLOSE, 0, 0);
#endif
}

// 5) 性能基准与 50 轮资源/内存泄漏压测（--perf-bench）
void runPerfBench() {
  using Clock = std::chrono::steady_clock;
  auto msOf = [](Clock::time_point a, Clock::time_point b) {
    return std::chrono::duration<double, std::milli>(b - a).count();
  };
  auto report = [](const char* label, std::vector<double> samples) {
    if (samples.empty()) return;
    const double cold = samples.front();
    std::sort(samples.begin(), samples.end());
    const double sum = std::accumulate(samples.begin(), samples.end(), 0.0);
    const double mean = sum / static_cast<double>(samples.size());
    const double p50 = samples[samples.size() / 2];
    const double p95 = samples[std::min(samples.size() - 1, (samples.size() * 95) / 100)];
    const double mx = samples.back();
    std::cout << std::left << std::setw(28) << label << " n=" << std::setw(3) << samples.size()
              << std::fixed << std::setprecision(2)
              << " cold=" << std::setw(7) << cold << "ms"
              << " mean=" << std::setw(7) << mean << "ms"
              << " p50=" << std::setw(7) << p50 << "ms"
              << " p95=" << std::setw(7) << p95 << "ms"
              << " max=" << std::setw(7) << mx << "ms\n";
  };

  struct ProcSnap {
    double ws_mb = 0, priv_mb = 0;
    DWORD gdi = 0, user = 0, handles = 0;
  };
  auto snapProc = []() -> ProcSnap {
    ProcSnap s;
#ifdef _WIN32
    PROCESS_MEMORY_COUNTERS_EX pmc{};
    if (GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&pmc), sizeof(pmc))) {
      s.ws_mb = static_cast<double>(pmc.WorkingSetSize) / (1024.0 * 1024.0);
      s.priv_mb = static_cast<double>(pmc.PrivateUsage) / (1024.0 * 1024.0);
    }
    s.gdi = GetGuiResources(GetCurrentProcess(), GR_GDIOBJECTS);
    s.user = GetGuiResources(GetCurrentProcess(), GR_USEROBJECTS);
    GetProcessHandleCount(GetCurrentProcess(), &s.handles);
#endif
    return s;
  };

  std::cout << std::unitbuf << "=== CUA Performance & Soak Benchmark ===\n";
  CuaTestHarness h;
  CHECK(h.plugin_mgr->setPluginEnabled("computer-use", true).ok());
  auto svc = h.plugin_mgr->services().get<dsh::plugin::CuaAccessService>();
  MockInteractionGate gate;
  gate.reply_label = "允许此应用（本次会话）";

  // 1) queryEnvStatus (UI 设置页重绘路径)
  {
    std::vector<double> v;
    for (int i = 0; i < 30; ++i) {
      auto t0 = Clock::now();
      auto st = svc->queryEnvStatus();
      auto t1 = Clock::now();
      (void)st;
      v.push_back(msOf(t0, t1));
    }
    report("queryEnvStatus (UI path)", std::move(v));
  }

  // 2) list_apps
  {
    std::vector<double> v;
    for (int i = 0; i < 10; ++i) {
      auto t0 = Clock::now();
      auto r = h.callCua({{"action", "list_apps"}}, "s-perf", &gate);
      auto t1 = Clock::now();
      CHECK(!r.is_error);
      v.push_back(msOf(t0, t1));
    }
    report("list_apps", std::move(v));
  }

  // 启动实机目标窗口 charmap.exe
  const std::string target_exe = "C:\\Windows\\System32\\charmap.exe";
  auto app_res = h.callCua({{"action", "get_app"}, {"selector", target_exe}}, "s-perf", &gate);
  CHECK(!app_res.is_error);
  const std::string handle = nlohmann::json::parse(app_res.output).value("app_handle", std::string{});
  auto lw = nlohmann::json::parse(h.callCua({{"action", "list_windows"}, {"app_handle", handle}}, "s-perf", &gate).output)["windows"];
  if (lw.empty()) {
    CHECK(!h.callCua({{"action", "launch_app"}, {"app_handle", handle}}, "s-perf", &gate).is_error);
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    lw = nlohmann::json::parse(h.callCua({{"action", "list_windows"}, {"app_handle", handle}}, "s-perf", &gate).output)["windows"];
  }
  CHECK(!lw.empty());
  if (lw.empty()) return;
  const std::string wid = lw[0].value("window_id", std::string{});
  const uint64_t hwnd_val = std::stoull(wid, nullptr, 0);
  struct Closer {
    uint64_t hv;
    ~Closer() {
#ifdef _WIN32
      if (hv != 0) PostMessageW(reinterpret_cast<HWND>(static_cast<uintptr_t>(hv)), WM_CLOSE, 0, 0);
#endif
    }
  } closer{hwnd_val};

  // 触发一次 activate（BringWindowToTop）确保测试目标窗口控件完成初始布局（避免 offscreen）
  (void)h.callCua({{"action", "activate"}, {"app_handle", handle}, {"window_id", wid}}, "s-perf", &gate);
  std::this_thread::sleep_for(std::chrono::milliseconds(200));

  // 3) get_app (cached consent)
  {
    std::vector<double> v;
    for (int i = 0; i < 10; ++i) {
      auto t0 = Clock::now();
      auto r = h.callCua({{"action", "get_app"}, {"selector", target_exe}}, "s-perf", &gate);
      auto t1 = Clock::now();
      CHECK(!r.is_error);
      v.push_back(msOf(t0, t1));
    }
    report("get_app (cached)", std::move(v));
  }

  // 4) list_windows
  {
    std::vector<double> v;
    for (int i = 0; i < 30; ++i) {
      auto t0 = Clock::now();
      auto r = h.callCua({{"action", "list_windows"}, {"app_handle", handle}}, "s-perf", &gate);
      auto t1 = Clock::now();
      CHECK(!r.is_error);
      v.push_back(msOf(t0, t1));
    }
    report("list_windows", std::move(v));
  }

  // 5) get_state (compact & details)
  std::string snap_id, edit_id, btn_id;
  {
    std::vector<double> v_compact, v_details;
    for (int i = 0; i < 30; ++i) {
      auto t0 = Clock::now();
      auto r = h.callCua({{"action", "get_state"}, {"app_handle", handle}, {"window_id", wid}}, "s-perf", &gate);
      auto t1 = Clock::now();
      CHECK(!r.is_error);
      v_compact.push_back(msOf(t0, t1));
    }
    for (int i = 0; i < 30; ++i) {
      auto t0 = Clock::now();
      auto r = h.callCua({{"action", "get_state"}, {"app_handle", handle}, {"window_id", wid}, {"details", true}},
                         "s-perf", &gate);
      auto t1 = Clock::now();
      CHECK(!r.is_error);
      v_details.push_back(msOf(t0, t1));
      if (i == 29 && r.program_value) {
        snap_id = r.program_value->value("snapshot_id", std::string{});
        const std::string tree = r.program_value->value("tree", std::string{});
        std::cout << "  [UIA elements=" << r.program_value->value("element_count", 0) << "] tree=" << tree.substr(0, 120) << "\n";
        edit_id = findTreeElementByRole(tree, "Edit", {"复制", "Characters to copy", "copy"});
        if (edit_id.empty()) edit_id = findTreeElementByRole(tree, "Edit");
        btn_id = findTreeElementByRole(tree, "Button", {"复制", "Copy", "选择", "Select"});
        std::cout << "  [targets edit_id=" << edit_id << " btn_id=" << btn_id << "]\n";
      }
    }
    report("get_state (compact)", std::move(v_compact));
    report("get_state (details=true)", std::move(v_details));
  }

  // 6) set_value & list_actions
  if (!edit_id.empty()) {
    std::vector<double> v;
    for (int i = 0; i < 5; ++i) {
      auto t0 = Clock::now();
      auto r = h.callCua({{"action", "set_value"},
                          {"app_handle", handle},
                          {"window_id", wid},
                          {"snapshot_id", snap_id},
                          {"element_id", edit_id},
                          {"value", "PERF-" + std::to_string(i)}},
                         "s-perf", &gate);
      auto t1 = Clock::now();
      if (r.is_error) std::cerr << "  set_value[" << i << "] err: " << r.output << "\n";
      CHECK(!r.is_error);
      v.push_back(msOf(t0, t1));
    }
    report("set_value (UIA)", std::move(v));
  }
  if (!btn_id.empty()) {
    std::vector<double> v;
    for (int i = 0; i < 30; ++i) {
      auto t0 = Clock::now();
      auto r = h.callCua({{"action", "list_actions"}, {"snapshot_id", snap_id}, {"element_id", btn_id}},
                         "s-perf", &gate);
      auto t1 = Clock::now();
      CHECK(!r.is_error);
      v.push_back(msOf(t0, t1));
    }
    report("list_actions (UIA)", std::move(v));
  }

  // 7) screenshot (采集 + PNG 编码 + 归一化 + 落盘)
  {
    std::vector<double> v;
    std::string last_method;
    for (int i = 0; i < 20; ++i) {
      auto t0 = Clock::now();
      auto r = h.callCua({{"action", "screenshot"}, {"app_handle", handle}, {"window_id", wid}}, "s-perf", &gate);
      auto t1 = Clock::now();
      CHECK(!r.is_error);
      if (r.meta) last_method = r.meta->value("captureMethod", std::string{});
      v.push_back(msOf(t0, t1));
    }
    std::cout << "  [screenshot method=" << last_method << "]\n";
    report("screenshot (full pipeline)", std::move(v));
  }

  // 8) 50 轮连续压测检查内存 / GDI / USER / 内核句柄泄漏（分别统计 get_state 与 screenshot 贡献）
  const ProcSnap b_uia = snapProc();
  for (int i = 0; i < 50; ++i) {
    auto st = h.callCua({{"action", "get_state"}, {"app_handle", handle}, {"window_id", wid}}, "s-perf", &gate);
    CHECK(!st.is_error);
  }
  const ProcSnap a_uia = snapProc();
  std::cout << "[SOAK 50x get_state] Handles: " << b_uia.handles << " -> " << a_uia.handles
            << " | GDI: " << b_uia.gdi << " -> " << a_uia.gdi << "\n";

  const ProcSnap before = snapProc();
  for (int i = 0; i < 50; ++i) {
    auto st = h.callCua({{"action", "get_state"}, {"app_handle", handle}, {"window_id", wid}}, "s-perf", &gate);
    CHECK(!st.is_error);
    auto sh = h.callCua({{"action", "screenshot"}, {"app_handle", handle}, {"window_id", wid}}, "s-perf", &gate);
    CHECK(!sh.is_error);
  }
  const ProcSnap after = snapProc();
  std::cout << std::fixed << std::setprecision(2)
            << "[SOAK 50x] WS: " << before.ws_mb << " -> " << after.ws_mb << " MB (delta "
            << (after.ws_mb - before.ws_mb) << " MB)\n"
            << "[SOAK 50x] Priv: " << before.priv_mb << " -> " << after.priv_mb << " MB (delta "
            << (after.priv_mb - before.priv_mb) << " MB)\n"
            << "[SOAK 50x] GDI: " << before.gdi << " -> " << after.gdi
            << " | USER: " << before.user << " -> " << after.user
            << " | Handles: " << before.handles << " -> " << after.handles << "\n";
  // 严格防泄漏护栏：50 轮复合操作后 GDI/USER 零增长（容忍 <= 4），句柄增量 <= 16，私有内存增量 <= 25 MB
  CHECK(after.gdi <= before.gdi + 4);
  CHECK(after.user <= before.user + 4);
  CHECK(after.handles <= before.handles + 16);
  CHECK(after.priv_mb - before.priv_mb <= 25.0);
}

}  // namespace

int main(int argc, char** argv) {
#ifdef _WIN32
  SetConsoleOutputCP(CP_UTF8);
  SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
#endif
  bool live_e2e = false;
  bool perf_bench = false;
  std::filesystem::path save_shot;
  for (int i = 1; i < argc; ++i) {
    const std::string_view a = argv[i];
    if (a == "--live-agent-e2e") live_e2e = true;
    else if (a == "--perf-bench") perf_bench = true;
    else if (a == "--save-screenshot" && i + 1 < argc) save_shot = argv[++i];
  }

  if (perf_bench) {
    runPerfBench();
  } else if (live_e2e) {
    testLiveAgentE2E(save_shot);
  } else {
    testCapabilitiesAndSelfGuard();
    testConsentModesAndSessionGrants();
    testRealDesktopWin32UiaWgcAndInput(save_shot);
  }

  if (g_failures == 0) {
    std::cout << "[PASS] All CUA checks passed!\n";
    return 0;
  }
  std::cerr << "[SUMMARY] " << g_failures << " check(s) failed.\n";
  return 1;
}
