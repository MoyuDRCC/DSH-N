#include "agent/interaction.h"
#include "agent/ptc_executor.h"
#include "agent/session_manager.h"
#include "agent/tool.h"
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
#include "plugin/desktop/cua/cua_program_host.h"
#include "plugin/desktop/cua/cua_protocol.h"
#include "plugin/desktop/cua/cua_ptc_bridge.h"
#include "plugin/desktop/cua/cua_runtime_hub.h"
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
    env.preset = "ptc";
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

// 1) 验证 PTC System SDK 提示词直接暴露 raw cua 协议工具 Schema（旧 globalThis.cua 对象门面 DTS 已移除），并随 block_system_input 切换协议分支
void testPtcSystemSdkPromptRawCua() {
  std::cout << "[TEST 1] PTC System SDK prompt exposes raw cua protocol schema...\n";
  PtcCuaHarness h;
  CHECK(h.plugin_mgr->setPluginEnabled("computer-use", true).ok());

  dsh::agent::ToolActivationContext act_ctx;
  act_ctx.preset = "ptc";
  dsh::agent::ScopedToolFilter filter;

  // 缺省 block_system_input=false：PTC System SDK 直接暴露 useSystemInput
  const std::string sdk_default = dsh::agent::PtcToolExecutor::buildSystemSdkPrompt(*h.tools, act_ctx, filter);
  CHECK(sdk_default.find("Available `run_code` tool `cua`:") != std::string::npos);
  CHECK(sdk_default.find("useSystemInput") != std::string::npos);

  CHECK(h.plugin_mgr->updatePluginConfig("computer-use", {{"block_system_input", true}}).ok());
  const std::string sdk_blocked = dsh::agent::PtcToolExecutor::buildSystemSdkPrompt(*h.tools, act_ctx, filter);
  CHECK(sdk_blocked.find("Available `run_code` tool `cua`:") != std::string::npos);
  CHECK(sdk_blocked.find("Available `run_code` tool `cua_run_code`:") == std::string::npos);
  dsh::agent::ToolActivationContext standalone_ctx;
  standalone_ctx.preset = "standard";
  const std::string sdk_standalone =
      dsh::agent::PtcToolExecutor::buildSystemSdkPrompt(*h.tools, standalone_ctx, filter);
  CHECK(sdk_standalone.find("Available `run_code` tool `cua_run_code`:") != std::string::npos);
  CHECK(sdk_standalone.find("timeoutMs?: number;") != std::string::npos);
  CHECK(sdk_blocked.find("interface CuaWindowHandle") == std::string::npos);
  CHECK(sdk_blocked.find("CuaAppHandle") == std::string::npos);
  CHECK(sdk_blocked.find("Available `run_code` tool `computer_use`:") == std::string::npos);
  CHECK(sdk_blocked.find("useSystemInput") == std::string::npos);

  CHECK(h.plugin_mgr->updatePluginConfig("computer-use", {{"block_system_input", false}}).ok());
  const std::string sdk_allowed = dsh::agent::PtcToolExecutor::buildSystemSdkPrompt(*h.tools, act_ctx, filter);
  CHECK(sdk_allowed.find("Available `run_code` tool `cua`:") != std::string::npos);
  CHECK(sdk_allowed.find("useSystemInput") != std::string::npos);
  std::cout << "  PTC raw cua protocol schema & system-input gating: OK\n";
}

// 2) 验证 PTC 运行期闭环：raw cua 对象 API（connectCua bridge）调用、WatchdogPausingInteractionGate 慢审批不误杀、inspect(screenshot) 按需注图、内部动作拦截与 UI 子卡片投影
void testPtcCuaExecutionWatchdogAndInspect() {
  std::cout << "[TEST 2] PTC raw cua object API execution, watchdog pause & inspect(img)...\n";
#ifdef _WIN32
  PtcCuaHarness h;
  CHECK(h.plugin_mgr->setPluginEnabled("computer-use", true).ok());
  CHECK(h.plugin_mgr->updatePluginConfig("computer-use", {{"block_system_input", true}}).ok());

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
         {"code", "var { connectCua } = await import('dsh:cua-bridge'); var cua = connectCua(() => tools.cua); const c = await cua.getCapabilities(); await cua.listApps(); inspect(c.platform);"}},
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
      systemInput: caps.systemInput,
      appId: app.appHandle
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
  CHECK(res_wd.output.find("\"systemInput\":false") != std::string::npos);

  // 2b) 未调用 inspect(shot) 时，win.screenshot() 返回 Image 句柄但绝不自动注入 extra_blocks
  gate.delay_ms = 0;
  ptc_cfg.default_timeout_ms = 15'000;
  ptc_cfg.max_timeout_ms = 15'000;
  const std::string code_no_inspect = R"JS(
    const found = await cua.findApps("charmap");
    const app = await cua.getApp("C:\\Windows\\System32\\charmap.exe");
    let wins = await app.getWindows();
    if (!wins.length) {
      await app.launch();
      wins = await app.getWindows();
    }
    const win = wins[0];
    const shot = await (await app.getWindow(win.windowId)).getScreenshot();
    console.log(JSON.stringify({
      foundCount: found.length,
      windowId: win.windowId,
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
    const wins = await app.getWindows();
    const win = await app.getWindow(wins[0].windowId);
    const img = await win.getScreenshot();
    const tree = await win.getAccessibilityTree();
    inspect(img, "charmap-verify");
    inspect({ inspected: true, w: img.width, h: img.height, treeHasEdit: /edit/i.test(tree) });
  )JS";
  auto res2 = dsh::agent::PtcToolExecutor::executeRunCode(
      "call-ptc-2", {{"description", "Capture and inspect charmap screenshot"}, {"code", code_with_inspect}},
      env, ss.get_token(), ptc_cfg);
  if (res2.is_error) {
    std::cerr << "  res2 error: " << res2.output << "\n";
  }
  CHECK(!res2.is_error);
  CHECK(res2.output.find("\"treeHasEdit\": true") != std::string::npos);
  CHECK(res2.extra_blocks.size() == 1);
  if (!res2.extra_blocks.empty()) {
    CHECK(res2.extra_blocks[0].type == dsh::llm::ContentBlock::Type::Image);
    CHECK(!res2.extra_blocks[0].image_hash.empty());
  }

  // 2c-2) 对象 API 的 moveBy 参数互斥校验在派发前拦截，不发送真实输入
  {
    const std::string code_moveby_guard = R"JS(
      const app = await cua.getApp("C:\\Windows\\System32\\charmap.exe");
      const wins = await app.getWindows();
      const win = await app.getWindow(wins[0].windowId);
      const errors = [];
      try { await win.mouseMove("e1", { moveBy: true }); } catch (e) { errors.push(String(e.message)); }
      try { await win.mouseMove([1, 2], { moveBy: true, relative: true }); } catch (e) { errors.push(String(e.message)); }
      try { await win.mouseMove([1.5, 2], { moveBy: true }); } catch (e) { errors.push(String(e.message)); }
      console.log(JSON.stringify(errors));
    )JS";
    auto res_mb = dsh::agent::PtcToolExecutor::executeRunCode(
        "call-ptc-moveby", {{"description", "Validate object API moveBy guards"}, {"code", code_moveby_guard}},
        env, ss.get_token(), ptc_cfg);
    if (res_mb.is_error) std::cerr << "  res_mb error: " << res_mb.output << "\n";
    CHECK(!res_mb.is_error);
    CHECK(res_mb.output.find("cannot use an element id") != std::string::npos);
    CHECK(res_mb.output.find("Using moveBy and relative together is not supported") != std::string::npos);
    CHECK(res_mb.output.find("signed 32-bit integer") != std::string::npos);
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


// 4) 协议适配：25 个方法均可通过 schema 校验并映射到旧引擎 action；setValue 非字符串必须显式拒绝
void testCuaProtocolAdapter() {
  using namespace dsh::plugin::cua;
  std::cout << "[TEST 4] CUA protocol adapter: 25 methods & setValue type guard...\n";

  struct MethodCase {
    const char* method;
    nlohmann::json params;
    const char* legacy_action;
  };
  const std::vector<MethodCase> cases = {
      {"getCapabilities", nlohmann::json::object(), "get_capabilities"},
      {"listApps", nlohmann::json::object(), "list_apps"},
      {"findApps", {{"query", "notepad"}}, "find_apps"},
      {"getApp", {{"selector", "notepad"}}, "get_app"},
      {"launchApp", {{"appHandle", "app"}}, "launch_app"},
      {"activate", {{"appHandle", "app"}}, "activate"},
      {"show", {{"appHandle", "app"}, {"windowId", "0x1"}}, "show"},
      {"listWindows", {{"appHandle", "app"}}, "list_windows"},
      {"getState",
       {{"appHandle", "app"}, {"windowId", "0x1"}, {"includeMenus", true}, {"showDiff", true},
        {"maxElements", 50}, {"maxDepth", 4}},
       "get_state"},
      {"listActions", {{"appHandle", "app"}, {"snapshotId", "s"}, {"elementId", "e1"}}, "list_actions"},
      {"getActionSchema", {{"action", "Invoke"}}, "get_action_schema"},
      {"performAction",
       {{"appHandle", "app"}, {"snapshotId", "s"}, {"elementId", "e1"}, {"action", "Invoke"},
        {"argument", nullptr}},
       "perform_action"},
      {"invoke", {{"appHandle", "app"}, {"snapshotId", "s"}, {"elementId", "e1"}}, "invoke"},
      {"toggleMouse",
       {{"appHandle", "app"}, {"windowId", "0x1"}, {"mouseButton", "left"}, {"direction", "down"}},
       "toggle_mouse"},
      {"mouseMove", {{"appHandle", "app"}, {"snapshotId", "s"}, {"elementId", "e1"}}, "mouse_move"},
      {"click",
       {{"appHandle", "app"}, {"windowId", "0x1"}, {"x", 12}, {"y", 34}, {"mouseButton", "right"},
        {"clickCount", 2}, {"holdMs", 120}, {"modifiers", nlohmann::json::array({"ctrl"})}},
       "click"},
      {"setValue", {{"appHandle", "app"}, {"snapshotId", "s"}, {"elementId", "e1"}, {"value", "hello"}},
       "set_value"},
      {"selectText", {{"appHandle", "app"}, {"snapshotId", "s"}, {"elementId", "e1"}, {"text", "hello"}},
       "select_text"},
      {"typeText", {{"appHandle", "app"}, {"text", "hello"}}, "type_text"},
      {"paste", {{"appHandle", "app"}, {"text", "hello"}, {"format", "text"}}, "paste"},
      {"pressKey", {{"appHandle", "app"}, {"key", "Enter"}}, "press_key"},
      {"sendKeyEvent", {{"appHandle", "app"}, {"key", "Enter"}, {"direction", "down"}}, "send_key_event"},
      {"scroll",
       {{"appHandle", "app"}, {"windowId", "0x1"}, {"x", 12}, {"y", 34}, {"deltaLinesX", 1},
        {"deltaLinesY", -1}},
       "scroll"},
      {"drag",
       {{"appHandle", "app"}, {"windowId", "0x1"}, {"fromX", 1}, {"fromY", 2}, {"toX", 3}, {"toY", 4}},
       "drag"},
      {"screenshot", {{"appHandle", "app"}, {"windowId", "0x1"}}, "screenshot"},
  };

  CHECK(cases.size() == 25);
  CHECK(cuaProtocolMethods().size() == 25);
  for (const auto& c : cases) {
    std::string err;
    const nlohmann::json args = {{"method", c.method}, {"params", c.params}};
    const auto req = parseCuaRequest(args, false, err);
    CHECK(req.has_value());
    if (!req) {
      std::cerr << "  parse failed for " << c.method << ": " << err << "\n";
      continue;
    }
    const auto legacy = cuaRequestToLegacyArgs(*req, err);
    CHECK(legacy.has_value());
    if (!legacy) {
      std::cerr << "  convert failed for " << c.method << ": " << err << "\n";
      continue;
    }
    CHECK((*legacy).value("action", std::string()) == c.legacy_action);
  }

  // 关键字段映射（协议驼峰 → 旧引擎 action 参数）
  {
    std::string err;
    const auto req = parseCuaRequest(
        {{"method", "getState"},
         {"params", {{"appHandle", "app"}, {"includeMenus", true}, {"showDiff", true},
                     {"maxElements", 50}, {"maxDepth", 4}}}},
        false, err);
    CHECK(req.has_value());
    if (req) {
      const auto legacy = cuaRequestToLegacyArgs(*req, err);
      CHECK(legacy.has_value());
      if (legacy) {
        CHECK(legacy->value("include_menus", false) == true);
        CHECK(legacy->value("show_diff", false) == true);
        CHECK(legacy->value("max_elements", 0) == 50);
        CHECK(legacy->value("max_depth", 0) == 4);
      }
    }
  }
  {
    std::string err;
    const auto req = parseCuaRequest(
        {{"method", "scroll"},
         {"params", {{"appHandle", "app"}, {"windowId", "0x1"}, {"x", 12}, {"y", 34},
                     {"deltaLinesX", 1}, {"deltaLinesY", -1}}}},
        false, err);
    CHECK(req.has_value());
    if (req) {
      const auto legacy = cuaRequestToLegacyArgs(*req, err);
      CHECK(legacy.has_value());
      if (legacy) {
        CHECK(legacy->value("delta_x", 0) == 1);
        CHECK(legacy->value("delta_y", 0) == -1);
      }
    }
  }

  // useSystemInput 仅在 SystemInputRequest 分支可接受，并映射为旧引擎 use_system_input
  {
    std::string err;
    const nlohmann::json args = {{"method", "click"},
                                 {"params", {{"appHandle", "app"}, {"windowId", "0x1"}, {"x", 10},
                                             {"y", 20}, {"useSystemInput", true}}}};
    CHECK(!parseCuaRequest(args, false, err).has_value());
    const auto req = parseCuaRequest(args, true, err);
    CHECK(req.has_value());
    if (req) {
      const auto legacy = cuaRequestToLegacyArgs(*req, err);
      CHECK(legacy.has_value());
      if (legacy) CHECK(legacy->value("use_system_input", false) == true);
    }
  }

  // moveBy：x/y 作为有符号 32 位位移，只接受窗口目标；与 elementId、relative 千分比坐标互斥
  {
    std::string err;
    const nlohmann::json args = {{"method", "mouseMove"},
                                 {"params", {{"appHandle", "app"}, {"windowId", "0x1"},
                                             {"x", -12}, {"y", 34}, {"moveBy", true}}}};
    const auto req = parseCuaRequest(args, false, err);
    CHECK(req.has_value());
    if (req) {
      const auto legacy = cuaRequestToLegacyArgs(*req, err);
      CHECK(legacy.has_value());
      if (legacy) {
        CHECK(legacy->value("action", std::string()) == "mouse_move");
        CHECK(legacy->value("move_by", false) == true);
        CHECK(legacy->value("x", 0) == -12);
        CHECK(legacy->value("y", 0) == 34);
      }
    }
  }
  {
    std::string err;
    const nlohmann::json with_sys = {{"method", "mouseMove"},
                                     {"params", {{"appHandle", "app"}, {"windowId", "0x1"}, {"x", 0},
                                                 {"y", 0}, {"moveBy", true}, {"useSystemInput", true}}}};
    CHECK(!parseCuaRequest(with_sys, false, err).has_value());
    const auto req = parseCuaRequest(with_sys, true, err);
    CHECK(req.has_value());
    if (req) {
      const auto legacy = cuaRequestToLegacyArgs(*req, err);
      CHECK(legacy.has_value());
      if (legacy) CHECK(legacy->value("use_system_input", false) == true);
    } else {
      std::cerr << "  moveBy system-input parse failed: " << err << "\n";
    }
  }
  const std::vector<nlohmann::json> bad_moveby = {
      {{"appHandle", "app"}, {"snapshotId", "s"}, {"elementId", "e1"}, {"moveBy", true}},
      {{"appHandle", "app"}, {"windowId", "0x1"}, {"x", 1}, {"y", 2}, {"relative", true}, {"moveBy", true}},
      {{"appHandle", "app"}, {"windowId", "0x1"}, {"x", 1.5}, {"y", 2}, {"moveBy", true}},
      {{"appHandle", "app"}, {"windowId", "0x1"}, {"x", 2147483648LL}, {"y", 2}, {"moveBy", true}},
      {{"appHandle", "app"}, {"windowId", "0x1"}, {"x", 1}, {"y", 2}, {"moveBy", false}},
      {{"appHandle", "app"}, {"x", 1}, {"y", 2}, {"moveBy", true}},
  };
  for (const auto& bad : bad_moveby) {
    std::string err;
    const nlohmann::json args = {{"method", "mouseMove"}, {"params", bad}};
    CHECK(!parseCuaRequest(args, false, err).has_value());
  }

  // setValue：schema 的 value 是任意 JsonValue，本地只支持字符串；非字符串必须显式报错，不得静默置空
  const std::vector<nlohmann::json> non_string_values = {
      nlohmann::json(42), nlohmann::json(true), nlohmann::json(nullptr),
      nlohmann::json::array({"x"}), nlohmann::json::object({{"checked", true}}),
  };
  for (const auto& bad : non_string_values) {
    std::string err;
    const nlohmann::json args = {{"method", "setValue"},
                                 {"params", {{"appHandle", "app"}, {"snapshotId", "s"},
                                             {"elementId", "e1"}, {"value", bad}}}};
    const auto req = parseCuaRequest(args, false, err);
    CHECK(req.has_value());
    if (!req) continue;
    const auto legacy = cuaRequestToLegacyArgs(*req, err);
    CHECK(!legacy.has_value());
    CHECK(err.find("setValue") != std::string::npos);
    CHECK(err.find("string") != std::string::npos);
  }
  {
    std::string err;
    const auto req = parseCuaRequest(
        {{"method", "setValue"},
         {"params", {{"appHandle", "app"}, {"snapshotId", "s"}, {"elementId", "e1"}, {"value", ""}}}},
        false, err);
    CHECK(req.has_value());
    if (req) {
      const auto legacy = cuaRequestToLegacyArgs(*req, err);
      CHECK(legacy.has_value());
      if (legacy) CHECK(legacy->value("value", std::string("x")).empty());
    }
  }

  // 未映射方法必须报错
  {
    std::string err;
    CuaRequest unknown;
    unknown.method = "_clipboard_get";
    unknown.params = nlohmann::json::object();
    CHECK(!cuaRequestToLegacyArgs(unknown, err).has_value());
    CHECK(err.find("UNSUPPORTED_METHOD") != std::string::npos);
  }
  // 真实 raw 对象 API 桥接脚本保留，旧门面 DTS/JS 已删除
  CHECK(buildCuaPtcBridgeModuleJs().find("export function connectCua") != std::string::npos);
  CHECK(buildCuaProgramInitializerJs().find("createCuaApi") != std::string::npos);
  std::cout << "  protocol 25-method mapping & setValue type guard: OK\n";
}

#ifdef _WIN32
// cua_run_code 程序扩展的宿主工具夹具
class FakeExtensionTool final : public dsh::agent::ITool {
public:
  dsh::llm::ToolSchema schema() const override {
    return {"ext_tool", "Fixture extension tool", {{"type", "object"}}};
  }
  dsh::agent::ToolResult execute(const nlohmann::json&, const dsh::agent::ToolExecutionContext&) override {
    dsh::agent::ToolResult tr;
    tr.output = "ext-ok";
    tr.program_value = nlohmann::json("ext-ok");
    return tr;
  }
};

// 5) CuaProgramHost：成功保留会话；JS 异常/悬空 Promise/超时/取消释放 runtime 与 native 程序状态并清理登记；错误行号不再被初始化脚本偏移
void testCuaProgramHostReleaseAndKnownSessions() {
  std::cout << "[TEST 5] CuaProgramHost release on failure/timeout/stop & known session cleanup...\n";
  struct HostHarness {
    TempDir tmp;
    std::string sid = "sess-cua-program-host";
    std::shared_ptr<dsh::plugin::cua::CuaRuntimeHub> hub;
    std::unique_ptr<dsh::plugin::cua::CuaProgramHost> host;
    dsh::agent::BatchExecutionEnv batch;

    HostHarness() {
      hub = std::make_shared<dsh::plugin::cua::CuaRuntimeHub>(tmp.path);
      host = std::make_unique<dsh::plugin::cua::CuaProgramHost>(hub);
      batch.session.session_id = sid;
      batch.execution_mode = dsh::agent::ToolExecutionMode::Ptc;
    }

    dsh::agent::ToolResult run(const nlohmann::json& args) {
      dsh::agent::ToolExecutionContext ctx;
      ctx.session_id = sid;
      ctx.call_id = "call-cua-program";
      ctx.batch_env = &batch;
      return host->run(ctx, args);
    }
  } h;

  // 成功执行保留 REPL 状态与待释放登记
  auto r1 = h.run({{"description", "declare marker"}, {"code", "var marker = 7; inspect('ready');"}});
  CHECK(!r1.is_error);
  CHECK(r1.output.find("ready") != std::string::npos);
  CHECK(h.host->knownSessionCount() == 1);
  auto r2 = h.run({{"description", "reuse marker"}, {"code", "inspect(marker + 1);"}});
  CHECK(!r2.is_error);
  CHECK(r2.output.find("8") != std::string::npos);

  // JS 异常（is_error）必须 disposeSession + releaseProgram，并清理 known_sessions_
  auto r_fail = h.run({{"description", "js exception"},
                       {"code", "marker = 100;\ninspect('before-error');\nthrow new Error('boom-js');"}});
  CHECK(r_fail.is_error);
  CHECK(r_fail.output.find("boom-js") != std::string::npos);
  CHECK(h.host->knownSessionCount() == 0);
  // disposeSession 标记状态丢失后，宿主把 fresh-environment reminder 并入本次结果
  CHECK(!r_fail.deferred_messages.empty());
  auto r_fresh = h.run({{"description", "fresh after js error"}, {"code", "inspect(typeof marker);"}});
  CHECK(!r_fresh.is_error);
  CHECK(r_fresh.output.find("undefined") != std::string::npos);
  CHECK(h.host->knownSessionCount() == 1);

  // 悬空 Promise（runtime 判定 is_error）同样释放
  auto r_dangle = h.run({{"description", "dangling promise"},
                         {"code", "var danglingMarker = 1;\nawait new Promise(() => {});"}});
  CHECK(r_dangle.is_error);
  CHECK(h.host->knownSessionCount() == 0);
  auto r_after_dangle = h.run({{"description", "fresh after dangling promise"},
                               {"code", "inspect(typeof danglingMarker);"}});
  CHECK(!r_after_dangle.is_error);
  CHECK(r_after_dangle.output.find("undefined") != std::string::npos);

  // 错误行号对应用户源码，不再被初始化脚本整体偏移
  auto r_line = h.run({{"description", "error line mapping"},
                       {"code", "const l1 = 1;\nconst l2 = 2;\nthrow new Error('line-marker');"}});
  CHECK(r_line.is_error);
  CHECK(r_line.output.find("line-marker") != std::string::npos);
  CHECK(r_line.output.find("<run_code>:3") != std::string::npos);
  CHECK(h.host->knownSessionCount() == 0);

  // 超时：保持既有 CODE_RUN_TIMEOUT 行为并释放登记
  auto r_timeout = h.run({{"description", "timeout loop"}, {"timeoutMs", 120}, {"code", "while (true) {}"}});
  CHECK(r_timeout.is_error);
  CHECK(r_timeout.output.find("CODE_RUN_TIMEOUT") != std::string::npos);
  CHECK(h.host->knownSessionCount() == 0);

  // 运行中 requestRelease：停止由 run() 收尾释放，登记不得在运行中被提前清理
  auto r_before_stop =
      h.run({{"description", "state before stop"}, {"code", "var stopMarker = 5; inspect(stopMarker);"}});
  CHECK(!r_before_stop.is_error);
  CHECK(h.host->knownSessionCount() == 1);
  h.host->requestReleaseAll();
  CHECK(h.host->knownSessionCount() == 0);

  dsh::agent::ToolResult r_stop;
  std::thread runner([&] {
    r_stop = h.run({{"description", "stop while running"}, {"timeoutMs", 5000}, {"code", "while (true) {}"}});
  });
  for (int i = 0; i < 400 && h.host->knownSessionCount() == 0; ++i) {
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  CHECK(h.host->knownSessionCount() == 1);
  std::this_thread::sleep_for(std::chrono::milliseconds(30));
  h.host->requestRelease(h.sid);
  runner.join();
  CHECK(r_stop.is_error);
  CHECK(r_stop.output.find("tool call aborted") != std::string::npos);
  CHECK(r_stop.output.find("CODE_RUN_TIMEOUT") == std::string::npos);
  CHECK(h.host->knownSessionCount() == 0);

  auto r_after_stop = h.run({{"description", "fresh after stop"}, {"code", "inspect(typeof stopMarker);"}});
  CHECK(!r_after_stop.is_error);
  CHECK(r_after_stop.output.find("undefined") != std::string::npos);
  CHECK(h.host->knownSessionCount() == 1);
  h.host->requestReleaseAll();
  CHECK(h.host->knownSessionCount() == 0);

  // 程序扩展：初始化语句追加到 globalThis.cua 之后（可绑定 tools.<tool_name>）；注册/注销重建运行时，disposer 幂等
  {
    dsh::agent::ToolRegistry ext_registry;
    ext_registry.registerTool(std::make_shared<FakeExtensionTool>());
    h.batch.tools = &ext_registry;
    const dsh::plugin::cua::CuaProgramExtension ext{
        "ext_tool", "globalThis.cua.callExt = () => tools.ext_tool({});"};
    auto off1 = h.host->registerExtension(ext);
    auto off2 = h.host->registerExtension(ext);
    CHECK((bool)off1 && (bool)off2);
    CHECK(h.host->extensionGeneration() == 1);
    auto r_ext = h.run({{"description", "extension tool binding"}, {"code", "inspect(await cua.callExt());"}});
    CHECK(!r_ext.is_error);
    CHECK(r_ext.output.find("ext-ok") != std::string::npos);

    // 同一 disposer 二次调用为 no-op；仍有共享注册时不移除绑定也不重建
    off1();
    off1();
    CHECK(h.host->extensionGeneration() == 1);
    auto r_ext_kept = h.run({{"description", "shared registration kept"},
                             {"code", "inspect(typeof cua.callExt);"}});
    CHECK(!r_ext_kept.is_error);
    CHECK(r_ext_kept.output.find("function") != std::string::npos);

    // 最后一个 disposer 移除扩展：重建运行时，新环境不再安装扩展初始化
    off2();
    CHECK(h.host->extensionGeneration() == 2);
    auto r_ext_gone = h.run({{"description", "extension removed"}, {"code", "inspect(typeof cua.callExt);"}});
    CHECK(!r_ext_gone.is_error);
    CHECK(r_ext_gone.output.find("undefined") != std::string::npos);

    // 无效扩展（空初始化语句）返回可用 disposer，并通过 extensionError 上报错误；不阻塞后续执行
    auto off_bad = h.host->registerExtension({"", ""});
    CHECK((bool)off_bad);
    CHECK(!h.host->extensionError().empty());
    off_bad();
    auto r_after_bad = h.run({{"description", "runs after bad extension"}, {"code", "inspect('still-runs');"}});
    CHECK(!r_after_bad.is_error);
    CHECK(r_after_bad.output.find("still-runs") != std::string::npos);
    h.batch.tools = nullptr;
    h.host->requestReleaseAll();
  }
  std::cout << "  program host release/known-session/line-map checks: OK\n";
}
#endif

}  // namespace

int main() {
#ifdef _WIN32
  SetConsoleOutputCP(CP_UTF8);
  SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
#endif
  testPtcSystemSdkPromptRawCua();
  testPtcCuaExecutionWatchdogAndInspect();
  testUiaDiffTrackerAddModifyRemove();
  testCuaProtocolAdapter();
#ifdef _WIN32
  testCuaProgramHostReleaseAndKnownSessions();
#endif

  if (g_failures == 0) {
    std::cout << "[PASS] All CUA PTC bridge, watchdog & UIPI checks passed!\n";
    return 0;
  }
  std::cerr << "[SUMMARY] " << g_failures << " check(s) failed.\n";
  return 1;
}
