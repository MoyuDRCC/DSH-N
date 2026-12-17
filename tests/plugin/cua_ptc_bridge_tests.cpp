#include "agent/interaction.h"
#include "agent/ptc_executor.h"
#include "agent/session_manager.h"
#include "agent/tool_batch.h"
#include "base/crypto.h"
#include "base/thread_pool.h"
#include "base/utf.h"
#include "compat/attachments.h"
#include "compat/credentials.h"
#include "compat/session_store.h"
#include "exec/ptc/ptc_js_runtime.h"
#include "exec/tools/builtin_tools.h"
#include "exec/world/local_world.h"
#include "exec/world/world_registry.h"
#include "llm/provider.h"
#include "net/http_transport.h"
#include "plugin/desktop/cua/cua_types.h"
#include "plugin/desktop/cua/cua_uia_diff.h"
#include "plugin/desktop/desktop_builtins.h"
#include "plugin/plugin_manager.h"
#include "plugin/services/cua_service.h"
#include "ui/model/ptc_projection.h"

#ifdef _WIN32
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  ifndef NOMINMAX
#    define NOMINMAX
#  endif
#  include <windows.h>
#endif

#include <atomic>
#include <chrono>
#include <filesystem>
#include <iostream>
#include <memory>
#include <string>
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
    path = std::filesystem::temp_directory_path() / ("dsh_cua_ptc_" + dsh::crypto::randomUuidV4().substr(0, 8));
    std::filesystem::create_directories(path);
  }
  ~TempDir() {
    std::error_code ec;
    std::filesystem::remove_all(path, ec);
  }
};

// 模拟慢速用户审批弹窗：故意延时超过 PTC 看门狗超时阈值，以验证 WatchdogPausingInteractionGate 确实暂停计时
class SlowApproveGate final : public dsh::agent::IUserInteractionGate {
public:
  int delay_ms = 0;
  std::string reply_label = "允许此应用（本次会话）";
  std::atomic<int> ask_count{0};

  dsh::agent::UserQuestionResponse askQuestions(
      std::string_view /*session_id*/,
      std::string_view /*call_id*/,
      const std::vector<dsh::agent::UserQuestionItem>& questions,
      std::stop_token stop) override {
    dsh::agent::UserQuestionResponse resp;
    if (questions.size() == 1 && dsh::agent::isCuaFirstUseQuestionItem(questions[0])) {
      resp.dismissed_by_user = true;
      resp.answers.push_back({std::string(dsh::agent::kCuaFirstUseAck)});
      return resp;
    }
    ask_count.fetch_add(1, std::memory_order_relaxed);
    const int steps = delay_ms / 25;
    for (int i = 0; i < steps; ++i) {
      if (stop.stop_requested()) {
        resp.cancelled = true;
        return resp;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(25));
    }
    for (size_t i = 0; i < questions.size(); ++i) {
      resp.answers.push_back({reply_label});
    }
    return resp;
  }
};

struct PtcCuaHarness {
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
  std::shared_ptr<dsh::agent::IPtcRuntime> ptc_rt;
  std::filesystem::path ws_dir;

  PtcCuaHarness() {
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
    ptc_rt = dsh::exec::makeQuickJsPtcRuntime();
  }

  ~PtcCuaHarness() {
    if (ptc_rt) ptc_rt->disposeSession("sess-ptc-cua");
    if (plugin_mgr) plugin_mgr->shutdownAll();
  }

  dsh::agent::BatchExecutionEnv makeEnv(std::string_view sid,
                                        dsh::agent::IUserInteractionGate* gate) const {
    dsh::agent::BatchExecutionEnv env;
    env.session.session_id = std::string(sid);
    env.session.workspace_uri = dsh::utf::wideToUtf8(ws_dir.wstring());
    env.execution_mode = dsh::agent::ToolExecutionMode::Ptc;
    env.dsh_home = tmp.path;
    env.approval_policy = "auto";
    env.model_supports_images = true;
    env.tools = tools.get();
    env.ptc_runtime = ptc_rt.get();
    env.bus = bus.get();
    env.attachments = att_store;
    env.interaction = gate;
    env.resolve_world = [w = worlds, s = env.session.session_id, ws = env.session.workspace_uri]() {
      return w->resolve(s, ws);
    };
    return env;
  }
};

// 1) 验证 PTC System SDK 提示词：省略冗余扁平 tools.computer_use，暴露简洁 declare const cua 并随 block_system_input 动态变化
void testPtcSystemSdkPromptFacade() {
  std::cout << "[TEST 1] PTC System SDK prompt exposes concise cua facade...\n";
  PtcCuaHarness h;
  CHECK(h.plugin_mgr->setPluginEnabled("computer-use", true).ok());
  CHECK(h.plugin_mgr->updatePluginConfig("computer-use", {{"block_system_input", true}}).ok());

  dsh::agent::ToolActivationContext act_ctx;
  dsh::agent::ScopedToolFilter filter;

  const std::string sdk_blocked = dsh::agent::PtcToolExecutor::buildSystemSdkPrompt(*h.tools, act_ctx, filter);
  CHECK(sdk_blocked.find("declare const cua:") != std::string::npos);
  CHECK(sdk_blocked.find("interface CuaWindowHandle") != std::string::npos);
  CHECK(sdk_blocked.find("computer_use(args:") == std::string::npos);
  CHECK(sdk_blocked.find("use_system_input?:") == std::string::npos);

  CHECK(h.plugin_mgr->updatePluginConfig("computer-use", {{"block_system_input", false}}).ok());
  const std::string sdk_allowed = dsh::agent::PtcToolExecutor::buildSystemSdkPrompt(*h.tools, act_ctx, filter);
  CHECK(sdk_allowed.find("declare const cua:") != std::string::npos);
  CHECK(sdk_allowed.find("use_system_input?:") != std::string::npos);
  CHECK(sdk_allowed.find("scroll(") != std::string::npos);
  std::cout << "  PTC CUA SDK facade & system-input gating: OK\n";
}

// 2) 验证 PTC 运行期闭环：globalThis.cua 调用、WatchdogPausingInteractionGate 慢审批不误杀、inspect(screenshot) 按需注图、内部动作拦截与 UI 子卡片投影
void testPtcCuaExecutionWatchdogAndInspect() {
  std::cout << "[TEST 2] PTC globalThis.cua execution, watchdog pause & inspect(img)...\n";
#ifdef _WIN32
  PtcCuaHarness h;
  CHECK(h.plugin_mgr->setPluginEnabled("computer-use", true).ok());
  CHECK(h.plugin_mgr->updatePluginConfig(
                        "computer-use",
                        {{"allow_all_apps", false}, {"block_system_input", true}, {"yield_on_user_input", false}})
            .ok());

  // 2a) 先热身 QuickJS 与 UIA，再将看门狗超时设为 1200ms、审批等待设为 2200ms：
  // 总墙钟 > 2200ms，但非审批耗时仅数毫秒；有 WatchdogPausingInteractionGate 保护必须成功！
  SlowApproveGate gate;
  auto env = h.makeEnv("sess-ptc-cua", &gate);
  std::stop_source ss;
  {
    dsh::agent::PtcExecutorConfig warm_cfg;
    warm_cfg.default_timeout_ms = 15'000;
    warm_cfg.max_timeout_ms = 15'000;
    auto warm = dsh::agent::PtcToolExecutor::executeRunCode(
        "call-ptc-warm",
        {{"description", "Warm up QuickJS, AppsFolder cache and CUA"},
         {"code", "const c = await cua.getCapabilities(); await cua.listApps(); inspect(c.platform);"}},
        env, ss.get_token(), warm_cfg);
    CHECK(!warm.is_error);
  }

  gate.delay_ms = 3000;
  dsh::agent::PtcExecutorConfig ptc_cfg;
  ptc_cfg.default_timeout_ms = 1800;
  ptc_cfg.max_timeout_ms = 1800;

  const std::string code_watchdog = R"JS(
    const caps = await cua.getCapabilities();
    const app = await cua.getApp("C:\\Windows\\System32\\charmap.exe");
    console.log(JSON.stringify({
      platform: caps.platform,
      backgroundInput: caps.backgroundInput,
      appId: app.app_id
    }));
  )JS";

  const auto wd_t0 = std::chrono::steady_clock::now();
  auto res_wd = dsh::agent::PtcToolExecutor::executeRunCode(
      "call-ptc-wd", {{"description", "Verify watchdog pause during CUA approval"}, {"code", code_watchdog}},
      env, ss.get_token(), ptc_cfg);
  const auto wd_elapsed_ms =
      std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - wd_t0).count();
  if (res_wd.is_error) {
    std::cerr << "  res_wd error (elapsed=" << wd_elapsed_ms << "ms): " << res_wd.output << "\n";
  }
  CHECK(!res_wd.is_error);
  CHECK(wd_elapsed_ms >= 2000);
  CHECK(gate.ask_count.load() == 1);
  CHECK(res_wd.output.find("\"backgroundInput\":true") != std::string::npos);

  // 2b) 未调用 inspect(shot) 时，win.screenshot() 返回 Image 句柄但绝不自动注入 extra_blocks
  gate.delay_ms = 0;
  ptc_cfg.default_timeout_ms = 15'000;
  ptc_cfg.max_timeout_ms = 15'000;
  const std::string code_no_inspect = R"JS(
    const found = await cua.findApps("charmap");
    const app = await cua.getApp("C:\\Windows\\System32\\charmap.exe");
    let wins = await app.listWindows();
    if (!wins.length) {
      await app.launch();
      wins = await app.listWindows();
    }
    const win = wins[0];
    const shot = await win.screenshot();
    console.log(JSON.stringify({
      foundCount: found.apps ? found.apps.length : 0,
      windowId: win.window_id,
      shotW: shot ? shot.width : 0,
      shotH: shot ? shot.height : 0
    }));
  )JS";

  auto res1 = dsh::agent::PtcToolExecutor::executeRunCode(
      "call-ptc-1", {{"description", "Capture charmap screenshot without inspect"}, {"code", code_no_inspect}},
      env, ss.get_token(), ptc_cfg);
  if (res1.is_error) {
    std::cerr << "  res1 error: " << res1.output << "\n";
  }
  CHECK(!res1.is_error);
  CHECK(res1.output.find("\"foundCount\":0") == std::string::npos);
  // 未调用 inspect(shot) 时，绝不自动把截图注入模型 extra_blocks！
  CHECK(res1.extra_blocks.empty());

  // 安全回归：直接通过 computer_use 工具调用内部 _clipboard_get 必须被严格拒绝
  {
    auto tool = h.tools->find("computer_use");
    CHECK(tool != nullptr);
    dsh::agent::ToolExecutionContext tctx;
    tctx.session_id = "sess-ptc-cua";
    tctx.workspace_root = env.session.workspace_uri;
    tctx.dsh_home = h.tmp.path;
    tctx.stop = ss.get_token();
    auto bad = tool->execute({{"action", "_clipboard_get"}}, tctx);
    CHECK(bad.is_error && bad.output.find("INVALID_ARGUMENT") != std::string::npos);
  }

  // 解析窗口 ID，测试结束时关闭 charmap
  uintptr_t charmap_hwnd = 0;
  if (const size_t pos = res1.output.find("\"windowId\":\""); pos != std::string::npos) {
    const size_t end = res1.output.find('"', pos + 12);
    if (end != std::string::npos) {
      const std::string wid = res1.output.substr(pos + 12, end - (pos + 12));
      charmap_hwnd = static_cast<uintptr_t>(std::stoull(wid, nullptr, 0));
    }
  }
  struct WinCloser {
    uintptr_t hv = 0;
    ~WinCloser() {
      if (hv) PostMessageW(reinterpret_cast<HWND>(hv), WM_CLOSE, 0, 0);
    }
  } closer{charmap_hwnd};

  // UIPI 完整性预检：普通权限的 charmap 窗口必须通过可控校验
  CHECK(charmap_hwnd != 0);
  if (charmap_hwnd != 0) {
    CHECK(dsh::plugin::cua::requireWindowControllable(charmap_hwnd).ok());
  }

  // 2c) 显式调用 inspect(shot) 时，截图必须进入 extra_blocks
  const std::string code_with_inspect = R"JS(
    const app = await cua.getApp("C:\\Windows\\System32\\charmap.exe");
    const wins = await app.listWindows();
    const img = await wins[0].screenshot();
    inspect(img, "charmap-verify");
    inspect({ inspected: true, w: img.width, h: img.height });
  )JS";
  auto res2 = dsh::agent::PtcToolExecutor::executeRunCode(
      "call-ptc-2", {{"description", "Capture and inspect charmap screenshot"}, {"code", code_with_inspect}},
      env, ss.get_token(), ptc_cfg);
  if (res2.is_error) {
    std::cerr << "  res2 error: " << res2.output << "\n";
  }
  CHECK(!res2.is_error);
  CHECK(res2.extra_blocks.size() == 1);
  if (!res2.extra_blocks.empty()) {
    CHECK(res2.extra_blocks[0].type == dsh::llm::ContentBlock::Type::Image);
    CHECK(!res2.extra_blocks[0].image_hash.empty());
  }

  // 2d) 验证 UI 投影层：canonical attachment.attachmentId 提取、图像块后文本提取、未结算子调用 interrupted 标记
  dsh::ui::PtcSubCallAggregator agg;
  std::vector<dsh::ui::TodoItemView> todos;
  dsh::compat::SessionEvent ev_start;
  ev_start.type = "tool/ptc-dispatch-start";
  ev_start.data = nlohmann::json{
      {"rootCallId", "call-ptc-2"},
      {"subCallId", "sub-shot-1"},
      {"name", "computer_use"},
      {"arguments", {{"action", "screenshot"}, {"window_id", "0x1234"}}},
  };
  CHECK(agg.feed(ev_start, env.session.workspace_uri, false, 1, 1, nullptr, todos));

  dsh::compat::SessionEvent ev_done;
  ev_done.type = "tool/ptc-dispatch";
  ev_done.data = nlohmann::json{
      {"rootCallId", "call-ptc-2"},
      {"subCallId", "sub-shot-1"},
      {"name", "computer_use"},
      {"isError", false},
      {"content",
       nlohmann::json::array({
           {{"type", "image"}, {"attachment", {{"attachmentId", "sha256:canon-img-99"}}}},
           {{"type", "text"}, {"text", "Captured 800x600 window"}},
       })},
      {"meta", {{"cardType", "computer_use_screenshot"}}},
  };
  CHECK(agg.feed(ev_done, env.session.workspace_uri, false, 1, 1, nullptr, todos));

  // 再追加一个尚未收到结果即被中断的运行中子调用，验证 settleParent 置位 interrupted=true
  dsh::compat::SessionEvent ev_hanging;
  ev_hanging.type = "tool/ptc-dispatch-start";
  ev_hanging.data = nlohmann::json{
      {"rootCallId", "call-ptc-2"},
      {"subCallId", "sub-click-2"},
      {"name", "computer_use"},
      {"arguments", {{"action", "click"}, {"window_id", "0x1234"}}},
  };
  CHECK(agg.feed(ev_hanging, env.session.workspace_uri, false, 1, 1, nullptr, todos));
  agg.settleParent("call-ptc-2");

  dsh::ui::ChatDisplayItem run_item;
  agg.attachToRunCodeItem("call-ptc-2", R"JSON({"code":"await win.screenshot()"})JSON", false, run_item);
  CHECK(run_item.sub_calls.size() == 2);
  if (run_item.sub_calls.size() == 2) {
    CHECK(run_item.sub_calls[0].card_type == "computer_use_screenshot");
    CHECK(run_item.sub_calls[0].image_attachment_id == "sha256:canon-img-99");
    CHECK(run_item.sub_calls[0].output_utf8 == "Captured 800x600 window");
    CHECK(!run_item.sub_calls[0].running && !run_item.sub_calls[0].interrupted);
    CHECK(!run_item.sub_calls[1].running && run_item.sub_calls[1].interrupted);
  }
  std::cout << "  Watchdog pause, inspect(img) & UI sub-call projection: OK\n";
#endif
}

// 3) 验证 UIA 增量 Diff 跟踪器：元素新增/修改/移除（无 UAF）、无变更、以及缺失 RuntimeId 安全回退全量树
void testUiaDiffTrackerAddModifyRemove() {
  std::cout << "[TEST 3] UIA DiffTracker add/modify/remove & fallback checks...\n";
#ifdef _WIN32
  dsh::plugin::cua::CuaUiaDiffTracker tracker;
  const uintptr_t live_hwnd = reinterpret_cast<uintptr_t>(GetDesktopWindow());
  const std::vector<dsh::plugin::cua::CuaUiaNodeRecord> base_nodes = {
      {-1, 0, "e1", "1.1", "[e1] Window \"Main\"", "fp-root"},
      {0, 1, "e2", "1.2", "[e2] Button \"OK\"", "fp-ok"},
      {0, 1, "e3", "1.3", "[e3] Button \"Temporary\"", "fp-del"},
      {0, 1, "e4", "1.4", "[e4] Text \"Static 1\"", "fp-s1"},
      {0, 1, "e5", "1.5", "[e5] Text \"Static 2\"", "fp-s2"},
      {0, 1, "e6", "1.6", "[e6] Text \"Static 3\"", "fp-s3"},
  };
  const std::string base_full =
      "[e1] Window \"Main\"\n  [e2] Button \"OK\"\n  [e3] Button \"Temporary\"\n"
      "  [e4] Text \"Static 1\"\n  [e5] Text \"Static 2\"\n  [e6] Text \"Static 3\"\n";

  auto first = tracker.updateAndMaybeDiff(nullptr, nullptr, "s-diff", live_hwnd, base_nodes, base_full, true);
  CHECK(!first.diff_applied);

  // 移除 e3（Temporary）、修改 e2、新增 e7，确认输出同时含 [+] [~] [-] 且无悬空基线访问
  const std::vector<dsh::plugin::cua::CuaUiaNodeRecord> next_nodes = {
      {-1, 0, "e1", "1.1", "[e1] Window \"Main\"", "fp-root"},
      {0, 1, "e2", "1.2", "[e2] Button \"OK (Ready)\"", "fp-ok-2"},
      {0, 1, "e4", "1.4", "[e4] Text \"Static 1\"", "fp-s1"},
      {0, 1, "e5", "1.5", "[e5] Text \"Static 2\"", "fp-s2"},
      {0, 1, "e6", "1.6", "[e6] Text \"Static 3\"", "fp-s3"},
      {0, 1, "e7", "1.7", "[e7] CheckBox \"Agree\"", "fp-new"},
  };
  const std::string next_full =
      "[e1] Window \"Main\"\n  [e2] Button \"OK (Ready)\"\n  [e4] Text \"Static 1\"\n"
      "  [e5] Text \"Static 2\"\n  [e6] Text \"Static 3\"\n  [e7] CheckBox \"Agree\"\n";
  auto diff = tracker.updateAndMaybeDiff(nullptr, nullptr, "s-diff", live_hwnd, next_nodes, next_full, true);
  CHECK(diff.diff_applied);
  CHECK(diff.text.find("[~] [e2] Button \"OK (Ready)\"") != std::string::npos);
  CHECK(diff.text.find("[+] [e7] CheckBox \"Agree\"") != std::string::npos);
  CHECK(diff.text.find("[-] [e3] Button \"Temporary\"") != std::string::npos);

  // 无变更检查
  auto steady = tracker.updateAndMaybeDiff(nullptr, nullptr, "s-diff", live_hwnd, next_nodes, next_full, true);
  CHECK(steady.diff_applied && steady.text.find("No UI changes") != std::string::npos);

  // 缺失 RuntimeId 节点必须自动回退全量树而非静默丢弃节点
  std::vector<dsh::plugin::cua::CuaUiaNodeRecord> missing_rid_nodes = next_nodes;
  missing_rid_nodes.push_back({0, 1, "e8", "", "[e8] Custom \"Anon\"", "fp-anon"});
  auto fallback = tracker.updateAndMaybeDiff(nullptr, nullptr, "s-diff", live_hwnd, missing_rid_nodes, next_full, true);
  CHECK(!fallback.diff_applied && !fallback.fallback_reason.empty());
  std::cout << "  UIA DiffTracker add/modify/remove/fallback: OK\n";
#endif
}

}  // namespace

int main() {
#ifdef _WIN32
  SetConsoleOutputCP(CP_UTF8);
  SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
#endif
  testPtcSystemSdkPromptFacade();
  testPtcCuaExecutionWatchdogAndInspect();
  testUiaDiffTrackerAddModifyRemove();

  if (g_failures == 0) {
    std::cout << "[PASS] All CUA PTC bridge, watchdog & UIPI checks passed!\n";
    return 0;
  }
  std::cerr << "[SUMMARY] " << g_failures << " check(s) failed.\n";
  return 1;
}
