#include "agent/agent_loop.h"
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
#include "net/http_transport.h"
#include "plugin/builtins/builtin_plugins.h"
#include "plugin/services/observability_services.h"
#include "plugin/services/session_ext_services.h"
#include "plugin/services/worktree_service.h"
#include "plugin/plugin_manager.h"
#include "ui/model/session_projector.h"

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <iostream>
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
    path = std::filesystem::temp_directory_path() / ("dsh_plug_t_" + dsh::crypto::randomUuidV4().substr(0, 8));
    std::filesystem::create_directories(path);
  }
  ~TempDir() {
    std::error_code ec;
    std::filesystem::remove_all(path, ec);
  }
};

class ScriptedMockProvider final : public dsh::llm::ILlmProvider {
public:
  using StepFn = std::function<dsh::Result<void>(const dsh::llm::GenerateRequest&,
                                                 const dsh::llm::ChunkCallback&,
                                                 std::stop_token)>;
  std::vector<StepFn> steps;
  size_t call_idx = 0;
  std::optional<dsh::llm::ModelSelection> last_review_selection;

  dsh::llm::ProviderInfo info() const override {
    dsh::compat::ModelDefinition m;
    m.id = "mock-model";
    m.name = "Mock Model";
    return {"mock", "Mock", "mock", {m}, 128000};
  }

  dsh::Result<void> generateStream(const dsh::llm::GenerateRequest& req,
                                   const dsh::llm::ChunkCallback& cb,
                                   std::stop_token stop) override {
    if (req.on_attempt_started) req.on_attempt_started();
    if (req.system_prompt.starts_with("REVIEW_POLICY")) {
      last_review_selection = req.selection;
      cb({dsh::llm::StreamChunk::Kind::TextDelta, 10, 0, R"({"risk":"low","decision":"allow"})", "", "", std::nullopt, ""});
      cb({dsh::llm::StreamChunk::Kind::FinishReason, 12, 0, "", "", "", std::nullopt, "stop"});
      return dsh::Result<void>::success();
    }
    if (req.system_prompt.starts_with("Create a concise title for an AI coding-assistant session")) {
      cb({dsh::llm::StreamChunk::Kind::TextDelta, 10, 0, "Refactor C++ PluginManager", "", "", std::nullopt, ""});
      cb({dsh::llm::StreamChunk::Kind::FinishReason, 12, 0, "", "", "", std::nullopt, "stop"});
      return dsh::Result<void>::success();
    }
    const size_t i = call_idx++;
    if (i < steps.size()) return steps[i](req, cb, stop);
    cb({dsh::llm::StreamChunk::Kind::TextDelta, 10, 0, "default-ok", "", "", std::nullopt, ""});
    cb({dsh::llm::StreamChunk::Kind::Usage, 15, 0, "", "", "", dsh::llm::TokenUsage{1000, 120, 800, 0}, ""});
    cb({dsh::llm::StreamChunk::Kind::FinishReason, 20, 0, "", "", "", std::nullopt, "stop"});
    return dsh::Result<void>::success();
  }
};

struct TestHarness {
  TempDir tmp;
  dsh::ThreadPool pool{4};
  std::shared_ptr<dsh::EventBus> bus = std::make_shared<dsh::EventBus>();
  std::shared_ptr<dsh::net::IHttpTransport> http = dsh::net::createDefaultHttpTransport();
  std::shared_ptr<dsh::compat::SessionStore> session_store;
  std::shared_ptr<dsh::compat::AttachmentStore> att_store;
  std::shared_ptr<dsh::compat::CredentialStore> cred_store;
  std::shared_ptr<dsh::llm::ProviderRegistry> providers;
  std::shared_ptr<ScriptedMockProvider> mock_llm = std::make_shared<ScriptedMockProvider>();
  std::shared_ptr<dsh::agent::ToolRegistry> tools = std::make_shared<dsh::agent::ToolRegistry>();
  std::shared_ptr<dsh::agent::SlashCommandRegistry> slash_cmds = std::make_shared<dsh::agent::SlashCommandRegistry>();
  std::shared_ptr<dsh::exec::WorldRegistry> worlds =
      std::make_shared<dsh::exec::WorldRegistry>(dsh::agent::SandboxMode::DangerFullAccess);
  std::shared_ptr<dsh::agent::SessionManager> session_mgr;
  std::unique_ptr<dsh::plugin::PluginManager> plugin_mgr;

  TestHarness() {
    session_store = std::make_shared<dsh::compat::SessionStore>(tmp.path / "sessions");
    att_store = std::make_shared<dsh::compat::AttachmentStore>(tmp.path);
    cred_store = std::make_shared<dsh::compat::CredentialStore>(tmp.path);
    providers = std::make_shared<dsh::llm::ProviderRegistry>(http, cred_store);
    providers->registerProvider(mock_llm);

    auto ws_dir = tmp.path / "workspace";
    std::filesystem::create_directories(ws_dir);
    auto base_world = std::make_shared<dsh::exec::LocalWorld>(ws_dir, dsh::agent::SandboxMode::DangerFullAccess);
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
  }
  ~TestHarness() {
    if (plugin_mgr) plugin_mgr->shutdownAll();
  }
};

// 1) 测试 PluginScope LIFO 清理顺序、拓扑依赖激活、反向级联停用及 KV Cache 工具顺序稳定性
void testLifecycleTopologyAndKvCacheOrder() {
  TestHarness h;
  std::vector<std::string> events_order;

  class TracePlugin final : public dsh::plugin::IPlugin {
  public:
    TracePlugin(std::string tag, std::vector<std::string>& log) : tag_(std::move(tag)), log_(log) {}
    dsh::Result<void> activate(dsh::plugin::PluginContext& ctx) override {
      log_.push_back("up:" + tag_);
      ctx.defer([this]() { log_.push_back("down1:" + tag_); });
      ctx.defer([this]() { log_.push_back("down2:" + tag_); });
      return dsh::Result<void>::success();
    }
    std::string tag_;
    std::vector<std::string>& log_;
  };

  dsh::plugin::PluginManifest m_child;
  m_child.id = "child";
  m_child.default_enabled = false;
  m_child.depends_on = {"parent"};
  h.plugin_mgr->registerBuiltin(m_child, [&]() { return std::make_unique<TracePlugin>("child", events_order); });

  dsh::plugin::PluginManifest m_parent;
  m_parent.id = "parent";
  m_parent.default_enabled = false;
  h.plugin_mgr->registerBuiltin(m_parent, [&]() { return std::make_unique<TracePlugin>("parent", events_order); });

  // 启用 child 时必须自动先拉起前置依赖 parent
  CHECK(h.plugin_mgr->setPluginEnabled("child", true).ok());
  CHECK(h.plugin_mgr->isActive("parent") && h.plugin_mgr->isActive("child"));
  CHECK(events_order.size() == 2 && events_order[0] == "up:parent" && events_order[1] == "up:child");

  // 停用 parent 时必须先按 LIFO 停用 child，再停用 parent
  events_order.clear();
  CHECK(h.plugin_mgr->setPluginEnabled("parent", false).ok());
  CHECK(!h.plugin_mgr->isActive("parent") && !h.plugin_mgr->isActive("child"));
  CHECK(events_order.size() == 4);
  CHECK(events_order[0] == "down2:child" && events_order[1] == "down1:child");
  CHECK(events_order[2] == "down2:parent" && events_order[3] == "down1:parent");

  // 验证注册全量内置插件后热切换任意插件时 ToolRegistry::schemas() 始终严格字典序稳定
  dsh::compat::NativeUiConfig cfg;
  dsh::plugin::registerHeadlessBuiltinPlugins(*h.plugin_mgr, cfg);
  h.plugin_mgr->startAll();

  const auto checkSorted = [&]() {
    const auto sc = h.tools->schemas();
    for (size_t i = 1; i < sc.size(); ++i) {
      if (!(sc[i - 1].name < sc[i].name)) return false;
    }
    return true;
  };
  CHECK(checkSorted());
  CHECK(h.plugin_mgr->setPluginEnabled("terminal-tools", true).ok());
  CHECK(h.tools->find("terminal_open") != nullptr);
  CHECK(checkSorted());
  CHECK(h.plugin_mgr->setPluginEnabled("terminal-tools", false).ok());
  CHECK(h.tools->find("terminal_open") == nullptr);
  CHECK(checkSorted());
}

// 2) 测试单调收敛 ApprovalDecision 与 AutoReview 插件策略审查
void testAutoReviewAndMonotonicApproval() {
  TestHarness h;
  dsh::compat::NativeUiConfig cfg;
  // 单元测试禁用远端市场外网拉取，避免后台 HTTPS 请求抢占线程池导致异步标题测试抖动
  cfg.plugins["plugin-market"].config = {{"indexes", nlohmann::json::array()}};
  dsh::plugin::registerHeadlessBuiltinPlugins(*h.plugin_mgr, cfg);
  h.plugin_mgr->startAll();
  CHECK(h.plugin_mgr->setPluginEnabled("auto-review", true).ok());

  const std::string ws = dsh::utf::wideToUtf8((h.tmp.path / "workspace").wstring());
  dsh::compat::SessionHeader hdr;
  hdr.id = "sess-ar";
  hdr.created_at_ms = 1000;
  hdr.cwd = ws;
  dsh::agent::AgentOptions opts;
  // 主会话带高推理等级/较小输出上限，用于验证审查请求不继承主会话的采样控制。
  opts.selection = {"mock", "mock-model", "high", 1024};
  opts.workspace_root = ws;
  opts.approval_policy = "auto";
  auto loop = h.session_mgr->createAndAttach(hdr, opts).value();

  int approval_prompts = 0;
  loop->setApprovalCallback([&](const dsh::agent::ToolPreExecuteContext&, std::string& deny) {
    ++approval_prompts;
    deny = "User denied in test";
    return false;
  });

  // c1: 低风险常规命令 git --version -> AutoReview LLM 返回 low+allow 自动放行（0 次人工弹窗）
  // c2: 高危 rm -rf / -> 硬护栏拦截并升级人工审批 AskUser
  // c3: 读取敏感凭据 .credentials.yaml -> 只读工具同样经过审查并升级 AskUser
  // c4: 读取隔离 SSH 凭据 dsh-native/.ssh-credentials.yaml -> 同样命中硬护栏升级 AskUser
  h.mock_llm->steps.push_back([](const dsh::llm::GenerateRequest&, const dsh::llm::ChunkCallback& cb, std::stop_token) {
    cb({dsh::llm::StreamChunk::Kind::ToolCallStart, 10, 0, "", "c1", "bash", std::nullopt, ""});
    cb({dsh::llm::StreamChunk::Kind::ToolCallDelta, 15, 0, R"({"command":"git --version"})", "c1", "bash", std::nullopt, ""});
    cb({dsh::llm::StreamChunk::Kind::ToolCallStart, 20, 1, "", "c2", "bash", std::nullopt, ""});
    cb({dsh::llm::StreamChunk::Kind::ToolCallDelta, 25, 1, R"({"command":"rm -rf /"})", "c2", "bash", std::nullopt, ""});
    cb({dsh::llm::StreamChunk::Kind::ToolCallStart, 30, 2, "", "c3", "read", std::nullopt, ""});
    cb({dsh::llm::StreamChunk::Kind::ToolCallDelta, 35, 2, R"({"file_path":".credentials.yaml"})", "c3", "read", std::nullopt, ""});
    cb({dsh::llm::StreamChunk::Kind::ToolCallStart, 36, 3, "", "c4", "read", std::nullopt, ""});
    cb({dsh::llm::StreamChunk::Kind::ToolCallDelta, 38, 3, R"({"file_path":"dsh-native/.ssh-credentials.yaml"})", "c4", "read", std::nullopt, ""});
    cb({dsh::llm::StreamChunk::Kind::FinishReason, 40, 0, "", "", "", std::nullopt, "tool_calls"});
    return dsh::Result<void>::success();
  });

  loop->enqueueMessage("Test auto review");
  CHECK(loop->runPendingTurns().ok());
  CHECK(approval_prompts == 3);

  const auto msgs = dsh::agent::deriveMessages(loop->eventsSnapshot());
  bool c1_ok = false, c2_blocked = false, c3_asked = false, c4_asked = false;
  for (const auto& m : msgs) {
    if (m.role != dsh::llm::Message::Role::Tool) continue;
    if (m.tool_call_id == "c1" && !m.is_error && m.content[0].text.find("git version") != std::string::npos) c1_ok = true;
    if (m.tool_call_id == "c2" && m.is_error && m.content[0].text.find("User denied") != std::string::npos) c2_blocked = true;
    if (m.tool_call_id == "c3" && m.is_error && m.content[0].text.find("User denied") != std::string::npos) c3_asked = true;
    if (m.tool_call_id == "c4" && m.is_error && m.content[0].text.find("User denied") != std::string::npos) c4_asked = true;
  }
  CHECK(c1_ok && c2_blocked && c3_asked && c4_asked);
  CHECK(h.mock_llm->last_review_selection.has_value());
  if (h.mock_llm->last_review_selection.has_value()) {
    const auto& review_sel = *h.mock_llm->last_review_selection;
    CHECK(review_sel.provider == "mock" && review_sel.model == "mock-model");
    CHECK(review_sel.reasoning_effort == "off");
    CHECK(review_sel.max_tokens == 8192);
    CHECK(review_sel.temperature.has_value() && *review_sel.temperature == 0.0);
  }
}

// 3) 测试真实 Git Worktree 创建/切换/退出与会话级 World 隔离
void testWorktreeSessionIsolation() {
  TestHarness h;
  dsh::compat::NativeUiConfig cfg;
  // 单元测试禁用远端市场外网拉取，避免后台 HTTPS 请求抢占线程池导致异步标题测试抖动
  cfg.plugins["plugin-market"].config = {{"indexes", nlohmann::json::array()}};
  dsh::plugin::registerHeadlessBuiltinPlugins(*h.plugin_mgr, cfg);
  h.plugin_mgr->startAll();
  CHECK(h.plugin_mgr->setPluginEnabled("worktree", true).ok());

  const auto repo_dir = h.tmp.path / "git_repo";
  std::filesystem::create_directories(repo_dir);
  dsh::exec::LocalWorld init_w(repo_dir, dsh::agent::SandboxMode::DangerFullAccess);
  CHECK(init_w.runCommand({"git init", {}, 10000}, {}).value().exit_code == 0);
  CHECK(init_w.runCommand({"git config user.email test@dsh.local && git config user.name DshTest", {}, 10000}, {}).value().exit_code == 0);
  CHECK(init_w.writeFile({"main.txt", "from-main\n", true}).ok());
  CHECK(init_w.runCommand({"git add . && git commit -m init", {}, 10000}, {}).value().exit_code == 0);

  const std::string repo_utf8 = dsh::utf::wideToUtf8(repo_dir.wstring());
  dsh::compat::SessionHeader hdr;
  hdr.id = "sess-wt";
  hdr.created_at_ms = 1000;
  hdr.cwd = repo_utf8;
  dsh::agent::AgentOptions opts;
  opts.selection = {"mock", "mock-model", "off", 1024};
  opts.workspace_root = repo_utf8;
  auto loop = h.session_mgr->createAndAttach(hdr, opts).value();

  auto wt_svc = h.plugin_mgr->services().get<dsh::plugin::WorktreeService>();
  CHECK(wt_svc != nullptr);

  auto entered = wt_svc->enterWorktree("sess-wt", repo_utf8, "feat-isolated", {});
  CHECK(entered.ok());
  CHECK(entered.value().branch == "feat-isolated");
  CHECK(entered.value().worktree_path != repo_utf8);

  // 通过内置 write 工具向 sess-wt 会话绑定的隔离 World 写入文件，主检出目录必须保持干净！
  auto write_tool = h.tools->find("write");
  dsh::agent::ToolExecutionContext tctx;
  tctx.session_id = "sess-wt";
  tctx.workspace_root = entered.value().worktree_path;
  tctx.world = h.worlds->resolve("sess-wt", repo_utf8);
  auto wr = write_tool->execute({{"file_path", "wt_only.txt"}, {"content", "isolated"}}, tctx);
  CHECK(!wr.is_error);
  CHECK(!std::filesystem::exists(repo_dir / "wt_only.txt"));
  CHECK(std::filesystem::exists(std::filesystem::path(dsh::utf::utf8ToWide(entered.value().worktree_path)) / "wt_only.txt"));

  // 验证冷读历史会话时可通过 plugin:worktree:entered 事件恢复工作树绑定与隔离 World
  const auto wt_proj_active = dsh::ui::SessionViewProjector::projectEvents(
      loop->eventsSnapshot(), {.workspace_utf8 = repo_utf8, .english = false});
  wt_svc->restoreSessionRecords("sess-wt-restored", wt_proj_active.plugin_records);
  CHECK(wt_svc->snapshot()->by_session.contains("sess-wt-restored"));
  CHECK(h.worlds->findSessionWorld("sess-wt-restored") != nullptr);

  // 退出工作树后会话世界恢复回原仓库目录，且冷读回放 plugin:worktree:exited 自动清理绑定
  CHECK(wt_svc->exitWorktree("sess-wt").ok());
  CHECK(h.worlds->findSessionWorld("sess-wt") == nullptr);
  const auto wt_proj_exited = dsh::ui::SessionViewProjector::projectEvents(
      loop->eventsSnapshot(), {.workspace_utf8 = repo_utf8, .english = false});
  wt_svc->restoreSessionRecords("sess-wt-restored", wt_proj_exited.plugin_records);
  CHECK(!wt_svc->snapshot()->by_session.contains("sess-wt-restored"));
  CHECK(h.worlds->findSessionWorld("sess-wt-restored") == nullptr);
}

// 4) 测试子智能体、Ralph 循环、历史会话搜索、动态标题、时间线、官网导入、持久终端与外部目录包
void testAllRemainingPluginsAndBundleLoader() {
  TestHarness h;
  dsh::compat::NativeUiConfig cfg;
  // 单元测试禁用远端市场外网拉取，避免后台 HTTPS 请求抢占线程池导致异步标题测试抖动
  cfg.plugins["plugin-market"].config = {{"indexes", nlohmann::json::array()}};
  dsh::plugin::registerHeadlessBuiltinPlugins(*h.plugin_mgr, cfg);
  h.plugin_mgr->startAll();

  CHECK(h.plugin_mgr->setPluginEnabled("session-search", true).ok());
  CHECK(h.plugin_mgr->setPluginEnabled("session-titles", true).ok());
  CHECK(h.plugin_mgr->setPluginEnabled("ralph", true).ok());
  CHECK(h.plugin_mgr->setPluginEnabled("badge-skill", true).ok());
  CHECK(h.plugin_mgr->setPluginEnabled("timeline", true).ok());
  CHECK(h.plugin_mgr->setPluginEnabled("session-inspector", true).ok());
  CHECK(h.plugin_mgr->setPluginEnabled("terminal-tools", true).ok());
  CHECK(h.plugin_mgr->setPluginEnabled("deepseek-chat-import", true).ok());
  CHECK(h.plugin_mgr->setPluginEnabled("plugin-market", true).ok());

  const std::string ws = dsh::utf::wideToUtf8((h.tmp.path / "workspace").wstring());

  // 4a) 测试 DeepSeek 官网对话导出导入 + 历史会话搜索工具 (session_search / session_read)
  const auto export_json_path = h.tmp.path / "conversations.json";
  {
    nlohmann::json exp = nlohmann::json::array({{
        {"title", "Architecture Migration Notes"},
        {"messages", nlohmann::json::array({
            {{"role", "user"}, {"content", "How do we design the C++ PluginScope?"}},
            {{"role", "assistant"}, {"reasoning_content", "Check RAII order"}, {"content", "Use LIFO cleanup vectors in PluginScope."}},
        })},
    }});
    std::ofstream out(export_json_path, std::ios::binary);
    out << exp.dump(2);
  }
  auto import_svc = h.plugin_mgr->services().get<dsh::plugin::ChatImportService>();
  CHECK(import_svc != nullptr);
  auto imp_res = import_svc->importFromFile(export_json_path, ws);
  CHECK(imp_res.ok() && imp_res.value().imported_sessions == 1);

  dsh::agent::ToolExecutionContext qctx;
  qctx.session_id = "caller-sess";
  qctx.workspace_root = ws;
  auto search_res = h.tools->find("session_search")->execute({{"query", "LIFO cleanup"}}, qctx);
  CHECK(!search_res.is_error && search_res.output.find("Architecture Migration Notes") != std::string::npos);

  auto read_res = h.tools->find("session_event_search")->execute(
      {{"session_id", imp_res.value().first_session_id}, {"query", "PluginScope"}}, qctx);
  CHECK(!read_res.is_error && read_res.output.find("PluginScope") != std::string::npos);

  // 跨工作区默认拒绝读取
  dsh::agent::ToolExecutionContext other_ws_ctx;
  other_ws_ctx.session_id = "other-sess";
  other_ws_ctx.workspace_root = dsh::utf::wideToUtf8((h.tmp.path / "other_ws").wstring());
  auto denied_read = h.tools->find("session_event_search")->execute(
      {{"session_id", imp_res.value().first_session_id}, {"query", "PluginScope"}}, other_ws_ctx);
  CHECK(denied_read.is_error);

  // 4b) 测试子智能体 subagent + Timeline 任务树更新 + 动态会话标题 + SessionViewProjector 富卡片投影
  dsh::compat::SessionHeader hdr;
  hdr.id = "sess-main";
  hdr.created_at_ms = 2000;
  hdr.cwd = ws;
  dsh::agent::AgentOptions opts;
  opts.selection = {"mock", "mock-model", "off", 1024};
  opts.workspace_root = ws;
  auto loop = h.session_mgr->createAndAttach(hdr, opts).value();

  // Turn 1: 调用 subagent、timeline_tree 与 timeline_tasks；子智能体内部收到 Step 2 返回结果
  h.mock_llm->steps.push_back([](const dsh::llm::GenerateRequest& req, const dsh::llm::ChunkCallback& cb, std::stop_token) {
    // 验证 badge-skill 已注入首轮消息的 <available_skills>
    bool saw_badge = false;
    for (const auto& m : req.messages) {
      for (const auto& b : m.content) {
        if (b.text.find("dsh-badge") != std::string::npos) saw_badge = true;
      }
    }
    CHECK(saw_badge);

    cb({dsh::llm::StreamChunk::Kind::ToolCallStart, 10, 0, "", "sub_c1", "subagent", std::nullopt, ""});
    cb({dsh::llm::StreamChunk::Kind::ToolCallDelta, 15, 0, R"({"prompt":"Inspect module","description":"Auditor","readonly":true})", "sub_c1", "subagent", std::nullopt, ""});
    cb({dsh::llm::StreamChunk::Kind::ToolCallStart, 20, 1, "", "tl_tree", "timeline_tree", std::nullopt, ""});
    cb({dsh::llm::StreamChunk::Kind::ToolCallDelta, 25, 1, R"({"action":"start","title":"Plugin Audit"})", "tl_tree", "timeline_tree", std::nullopt, ""});
    cb({dsh::llm::StreamChunk::Kind::ToolCallStart, 26, 2, "", "tl_c1", "timeline_tasks", std::nullopt, ""});
    cb({dsh::llm::StreamChunk::Kind::ToolCallDelta, 27, 2, R"({"tasks":[{"id":"1","title":"Audit plugins","status":"done"}]})", "tl_c1", "timeline_tasks", std::nullopt, ""});
    cb({dsh::llm::StreamChunk::Kind::Usage, 28, 0, "", "", "", dsh::llm::TokenUsage{2000, 150, 1600, 0}, ""});
    cb({dsh::llm::StreamChunk::Kind::FinishReason, 30, 0, "", "", "", std::nullopt, "tool_calls"});
    return dsh::Result<void>::success();
  });
  h.mock_llm->steps.push_back([](const dsh::llm::GenerateRequest&, const dsh::llm::ChunkCallback& cb, std::stop_token) {
    cb({dsh::llm::StreamChunk::Kind::TextDelta, 10, 0, "Subagent audit done!", "", "", std::nullopt, ""});
    cb({dsh::llm::StreamChunk::Kind::Usage, 18, 0, "", "", "", dsh::llm::TokenUsage{500, 60, 400, 0}, ""});
    cb({dsh::llm::StreamChunk::Kind::FinishReason, 20, 0, "", "", "", std::nullopt, "stop"});
    return dsh::Result<void>::success();
  });
  h.mock_llm->steps.push_back([](const dsh::llm::GenerateRequest&, const dsh::llm::ChunkCallback& cb, std::stop_token) {
    cb({dsh::llm::StreamChunk::Kind::TextDelta, 10, 0, "Turn 1 complete.", "", "", std::nullopt, ""});
    cb({dsh::llm::StreamChunk::Kind::Usage, 18, 0, "", "", "", dsh::llm::TokenUsage{2500, 100, 2000, 0}, ""});
    cb({dsh::llm::StreamChunk::Kind::FinishReason, 20, 0, "", "", "", std::nullopt, "stop"});
    return dsh::Result<void>::success();
  });

  loop->enqueueMessage("Initial short hi");
  CHECK(loop->runPendingTurns().ok());

  // Turn 2: 验证 session-titles 异步 LLM 生成会话标题
  loop->enqueueMessage("Refactor C++ PluginManager with reverse dependency guard");
  CHECK(loop->runPendingTurns().ok());

  std::string updated_title;
  for (int attempt = 0; attempt < 75; ++attempt) {
    updated_title = dsh::agent::extractSessionTitle(loop->eventsSnapshot(), 80);
    if (updated_title.find("Refactor C++ PluginManager") != std::string::npos) break;
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
  }
  CHECK(updated_title.find("Refactor C++ PluginManager") != std::string::npos);

  const auto snap_events = loop->eventsSnapshot();
  // 验证 TimelineService 与 SessionInspectorService
  auto tl_svc = h.plugin_mgr->services().get<dsh::plugin::TimelineService>();
  CHECK(tl_svc && tl_svc->snapshot()->by_session.at("sess-main").overall_percent == 100);

  auto insp_svc = h.plugin_mgr->services().get<dsh::plugin::SessionInspectorService>();
  const auto insp_rows = insp_svc->inspectEvents(snap_events);
  CHECK(!insp_rows.empty());

  // 验证 SessionViewProjector 冷读投影完整保留 tool_meta (cardType=subagent) 与 plugin:timeline:* 记录
  const auto proj = dsh::ui::SessionViewProjector::projectEvents(
      snap_events, {.workspace_utf8 = ws, .english = false});
  bool found_subagent_card = false;
  for (const auto& it : proj.items) {
    if (it.tool_card_type == "subagent" && it.hasToolMeta()) {
      found_subagent_card = true;
    }
  }
  CHECK(found_subagent_card);
  CHECK(!proj.plugin_records.empty());

  // 验证 TimelineService 可从冷读投影的 plugin_records 完整重建会话进度与任务树
  tl_svc->restoreSessionRecords("sess-cold-restored", proj.plugin_records);
  CHECK(tl_svc->snapshot()->by_session.contains("sess-cold-restored"));
  CHECK(tl_svc->snapshot()->by_session.at("sess-cold-restored").overall_percent == 100);

  // 子智能体审批策略固定为 never，越权 require_escalated 确定性拒绝且绝不触发父级交互审批弹窗
  int inherited_approvals = 0;
  loop->setApprovalCallback([&](const dsh::agent::ToolPreExecuteContext&, std::string&) {
    ++inherited_approvals;
    return true;
  });
  h.mock_llm->call_idx = h.mock_llm->steps.size();
  bool saw_denied_notice = false;
  h.mock_llm->steps.push_back([](const dsh::llm::GenerateRequest&, const dsh::llm::ChunkCallback& cb, std::stop_token) {
    cb({dsh::llm::StreamChunk::Kind::ToolCallStart, 10, 0, "", "sub_mut_1", "write", std::nullopt, ""});
    cb({dsh::llm::StreamChunk::Kind::ToolCallDelta, 15, 0, R"({"file_path":"child_wrote.txt","content":"ok","sandbox_permissions":"require_escalated"})", "sub_mut_1", "write", std::nullopt, ""});
    cb({dsh::llm::StreamChunk::Kind::FinishReason, 20, 0, "", "", "", std::nullopt, "tool_calls"});
    return dsh::Result<void>::success();
  });
  h.mock_llm->steps.push_back([](const dsh::llm::GenerateRequest& req, const dsh::llm::ChunkCallback& cb, std::stop_token) {
    bool saw_denied = false;
    for (const auto& m : req.messages) {
      if (m.role == dsh::llm::Message::Role::Tool && m.is_error) {
        for (const auto& b : m.content) {
          if (b.text.find("APPROVAL_DENIED") != std::string::npos) saw_denied = true;
        }
      }
    }
    cb({dsh::llm::StreamChunk::Kind::TextDelta, 10, 0, saw_denied ? "Escalation denied as expected" : "Unexpected", "", "", std::nullopt, ""});
    cb({dsh::llm::StreamChunk::Kind::FinishReason, 20, 0, "", "", "", std::nullopt, "stop"});
    return dsh::Result<void>::success();
  });
  // 子代理默认异步激活；等待结算后由父会话下一轮模型消费带 closing message 的 inbox 通知
  h.mock_llm->steps.push_back([&](const dsh::llm::GenerateRequest& req, const dsh::llm::ChunkCallback& cb, std::stop_token) {
    for (const auto& m : req.messages) {
      for (const auto& b : m.content) {
        if (b.text.find("Escalation denied as expected") != std::string::npos) saw_denied_notice = true;
      }
    }
    cb({dsh::llm::StreamChunk::Kind::TextDelta, 10, 0, "Denial notice acknowledged.", "", "", std::nullopt, ""});
    cb({dsh::llm::StreamChunk::Kind::FinishReason, 20, 0, "", "", "", std::nullopt, "stop"});
    return dsh::Result<void>::success();
  });
  dsh::agent::ToolExecutionContext sub_ctx;
  sub_ctx.session_id = "sess-main";
  sub_ctx.workspace_root = ws;
  auto sub_mut_res = h.tools->find("subagent")->execute(
      {{"prompt", "Create child_wrote.txt"}, {"description", "Writer"}, {"readonly", false}}, sub_ctx);
  CHECK(!sub_mut_res.is_error && inherited_approvals == 0);
  CHECK(sub_mut_res.output.find("Started subagent") != std::string::npos);
  auto wait_res = h.tools->find("wait_agent")->execute({{"timeout_ms", 20000}}, sub_ctx);
  CHECK(!wait_res.is_error);
  if (!wait_res.is_error) CHECK(nlohmann::json::parse(wait_res.output).value("timedOut", true) == false);
  CHECK(loop->runPendingTurns().ok() && saw_denied_notice);
  CHECK(inherited_approvals == 0);
  CHECK(!std::filesystem::exists(h.tmp.path / "workspace" / "child_wrote.txt"));

  // 验证 /ralph 斜杠指令已挂载并正确展开目标提示词
  auto ralph_slash = h.slash_cmds->tryDispatch("/ralph Polish all UI slots", {"sess-main", ws, 0, false});
  CHECK(ralph_slash.has_value() && ralph_slash->ok());
  if (ralph_slash.has_value() && ralph_slash->ok()) {
    CHECK(ralph_slash->value().kind == dsh::agent::SlashCommandOutcome::Kind::SubmitPrompt);
    CHECK(ralph_slash->value().message_or_prompt.find("Polish all UI slots") != std::string::npos);
  }

  // 4c) 测试持久终端跨命令保持工作目录及会话销毁自动回收
  const auto sub_dir = h.tmp.path / "workspace" / "nested_dir";
  std::filesystem::create_directories(sub_dir);
  auto t_open = h.tools->find("terminal_open")->execute({{"cwd", ws}}, qctx);
  CHECK(!t_open.is_error && t_open.meta.has_value());
  const std::string tid = (*t_open.meta)["terminalId"].get<std::string>();
  CHECK(!h.tools->find("terminal_exec")->execute({{"sessionId", tid}, {"command", "cd nested_dir"}}, qctx).is_error);
  auto term_svc = h.plugin_mgr->services().get<dsh::plugin::PersistentTerminalService>();
  auto terms = term_svc->listTerminals();
  CHECK(terms.size() == 1 && terms[0].cwd.find("nested_dir") != std::string::npos);
  // 会话销毁广播应自动清理该会话绑定的持久终端
  h.bus->publish(dsh::agent::SessionDisposedNotice{"caller-sess"});
  CHECK(term_svc->listTerminals().empty());

  // 4d) 测试 PluginMarket 默认 0 假条目 + 外部目录包安装及斜杠命令模板展开
  auto market_svc = h.plugin_mgr->services().get<dsh::plugin::PluginMarketService>();
  CHECK(market_svc != nullptr && market_svc->snapshot()->entries.empty());
  const nlohmann::json bundle_spec = {
      {"id", "ext.code-reviewer"},
      {"name_zh", "代码审查"},
      {"name_en", "Code Reviewer"},
      {"commands", nlohmann::json::array({{
          {"name", "review"},
          {"summary_en", "Review target files"},
          {"prompt_template", "Review carefully: {{args}}"},
      }})},
  };
  auto inst = h.plugin_mgr->installBundleSpec(bundle_spec, {}, true);
  CHECK(inst.ok() && h.plugin_mgr->isActive("ext.code-reviewer"));

  auto slash_out = h.slash_cmds->tryDispatch("/review src/plugin", {"sess-main", ws, 0, false});
  CHECK(slash_out.has_value() && slash_out->ok());
  if (slash_out.has_value() && slash_out->ok()) {
    CHECK(slash_out->value().kind == dsh::agent::SlashCommandOutcome::Kind::SubmitPrompt);
    CHECK(slash_out->value().message_or_prompt.find("src/plugin") != std::string::npos);
  }

  CHECK(h.plugin_mgr->uninstallBundle("ext.code-reviewer").ok());
  CHECK(!h.plugin_mgr->getPluginInfo("ext.code-reviewer").has_value());
}

void testOptionalPluginListingRule() {
  auto optional = [] {
    dsh::plugin::PluginRuntimeInfo p;
    p.manifest.source = dsh::plugin::PluginSource::Builtin;
    p.manifest.experimental = true;
    return p;
  };
  CHECK(dsh::plugin::isOptionalPluginListed(optional()));
  auto gated = optional();
  gated.manifest.hidden_until_enabled = true;
  CHECK(!dsh::plugin::isOptionalPluginListed(gated));
  gated.enabled_intent = true;
  CHECK(dsh::plugin::isOptionalPluginListed(gated));
  gated.enabled_intent = false;
  gated.state = dsh::plugin::PluginState::Active;
  CHECK(dsh::plugin::isOptionalPluginListed(gated));
  gated.manifest.hidden_from_manager = true;
  CHECK(!dsh::plugin::isOptionalPluginListed(gated));
  auto connector = optional();
  connector.manifest.official_connector = true;
  CHECK(!dsh::plugin::isOptionalPluginListed(connector));
  connector.manifest.official_connector = false;
  connector.manifest.on_demand_official = true;
  connector.manifest.experimental = false;
  CHECK(dsh::plugin::isOptionalPluginListed(connector));
  auto plain = optional();
  plain.manifest.experimental = false;
  CHECK(!dsh::plugin::isOptionalPluginListed(plain));
  CHECK(dsh::plugin::isVisibleInPluginsPage(plain));
  auto bundle = optional();
  bundle.manifest.source = dsh::plugin::PluginSource::Bundle;
  CHECK(!dsh::plugin::isOptionalPluginListed(bundle));
  auto connectorInstalled = optional();
  connectorInstalled.manifest.official_connector = true;
  CHECK(dsh::plugin::isListedInPersonalizedPagesCatalog(connectorInstalled));
  connectorInstalled.installed = false;
  CHECK(!dsh::plugin::isListedInPersonalizedPagesCatalog(connectorInstalled));
  gated.manifest.hidden_from_manager = false;
  gated.state = dsh::plugin::PluginState::Disabled;
  gated.enabled_intent = false;
  CHECK(!dsh::plugin::isVisibleInPluginsPage(gated));
  gated.enabled_intent = true;
  CHECK(dsh::plugin::isVisibleInPluginsPage(gated));
}


// 5) 已退役翻译/时间线字段只在对应插件激活时阻断，且阻断文案给出迁移落点。
void testRetiredFieldsOnlyBlockActivePlugins() {
  {
    TestHarness h;
    dsh::plugin::registerHeadlessBuiltinPlugins(*h.plugin_mgr, {});
    h.plugin_mgr->startAll();
    CHECK(h.plugin_mgr->updatePluginConfig("timeline", {{"report_reasoning_effort", "high"}}).ok());
    auto enabled = h.plugin_mgr->setPluginEnabled("timeline", true);
    CHECK(!enabled.ok());
    CHECK(enabled.error().message.find("auxiliary-model-timeline-report") != std::string::npos);
  }
  {
    TestHarness h;
    dsh::plugin::registerHeadlessBuiltinPlugins(*h.plugin_mgr, {});
    h.plugin_mgr->startAll();
    CHECK(h.plugin_mgr->updatePluginConfig("cot-translation", {{"provider", "llm"}, {"deepseek_timeout_ms", 120000}}).ok());
    auto enabled = h.plugin_mgr->setPluginEnabled("cot-translation", true);
    CHECK(!enabled.ok());
    CHECK(enabled.error().message.find("llmTimeoutMs") != std::string::npos);
    CHECK(h.plugin_mgr->updatePluginConfig("cot-translation", {{"deepseek_timeout_ms", 60000}, {"provider", "deepseek-account"}}).ok());
    enabled = h.plugin_mgr->setPluginEnabled("cot-translation", true);
    CHECK(!enabled.ok());
    CHECK(enabled.error().message.find("auxiliary-model-translation") != std::string::npos);
    CHECK(h.plugin_mgr->updatePluginConfig("cot-translation", {{"provider", "llm"}}).ok());
    enabled = h.plugin_mgr->setPluginEnabled("cot-translation", true);
    CHECK(enabled.ok());
  }
}

}  // namespace

int main() {
  try {
    std::cout << "[0/4] testOptionalPluginListingRule..." << std::endl;
    testOptionalPluginListingRule();
    std::cout << "[1/4] testLifecycleTopologyAndKvCacheOrder..." << std::endl;
    testLifecycleTopologyAndKvCacheOrder();
    std::cout << "[2/4] testAutoReviewAndMonotonicApproval..." << std::endl;
    testAutoReviewAndMonotonicApproval();
    std::cout << "[3/4] testWorktreeSessionIsolation..." << std::endl;
    testWorktreeSessionIsolation();
    std::cout << "[4/4] testAllRemainingPluginsAndBundleLoader..." << std::endl;
    testAllRemainingPluginsAndBundleLoader();
    std::cout << "[5/5] testRetiredFieldsOnlyBlockActivePlugins..." << std::endl;
    testRetiredFieldsOnlyBlockActivePlugins();
  } catch (const std::exception& ex) {
    std::cerr << "[FATAL] Uncaught exception: " << ex.what() << std::endl;
    return 1;
  }

  if (g_failures == 0) {
    std::cout << "[PASS] All plugin runtime & builtin plugin tests passed.\n";
    return 0;
  }
  std::cerr << "[FAIL] " << g_failures << " check(s) failed.\n";
  return 1;
}
