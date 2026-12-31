#include "agent/agent_loop.h"
#include "agent/session_manager.h"
#include "agent/surface.h"
#include "base/crypto.h"
#include "base/utf.h"
#include "compat/attachments.h"
#include "compat/config_store.h"
#include "compat/credentials.h"
#include "compat/session_store.h"
#include "compat/session_search_match.h"
#include "compat/session_search_service.h"
#include "exec/tools/builtin_tools.h"
#include "exec/world/local_world.h"
#include "exec/world/world_registry.h"
#include "net/http_transport.h"
#include "plugin/builtins/builtin_plugins.h"
#include "plugin/builtins/subagent_mount.h"
#include "plugin/host_api_dispatcher.h"
#include "plugin/services/external_plugin_service.h"
#include "plugin/services/observability_services.h"
#include "plugin/services/session_ext_services.h"
#include "plugin/services/worktree_service.h"
#include "plugin/plugin_manager.h"
#include "proto/rpc/jsonrpc_peer.h"
#include "ui/model/session_projector.h"

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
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
  int review_requests = 0;
  std::vector<std::string> review_replies;  // 可选：按顺序消费的审查回复（用于非法答案重试测试）
  size_t review_reply_idx = 0;
  bool last_review_saw_feedback = false;
  std::string review_reply =
      R"({"verdicts":[{"index":1,"risk":"low","userApproval":"direct","outcome":"allow","rationale":"read-only version query"}]})";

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
      ++review_requests;
      last_review_saw_feedback = false;
      for (const auto& m : req.messages) {
        for (const auto& blk : m.content) {
          if (blk.type == dsh::llm::ContentBlock::Type::Text &&
              blk.text.find("review feedback") != std::string::npos) {
            last_review_saw_feedback = true;
          }
        }
      }
      std::string reply = review_reply;
      if (review_reply_idx < review_replies.size()) reply = review_replies[review_reply_idx];
      ++review_reply_idx;
      cb({dsh::llm::StreamChunk::Kind::TextDelta, 10, 0, reply, "", "", std::nullopt, ""});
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

  auto toolError = [&](const std::string& call_id) {
    std::string code;
    for (const auto& ev : loop->eventsSnapshot()) {
      if (ev.type != "tool/result" || !ev.data.contains("error") || !ev.data["error"].is_object()) continue;
      const auto& msg = ev.data.value("message", nlohmann::json::object());
      if (dsh::llm::jsonStrOr(msg, "toolCallId") == call_id) code = ev.data["error"].value("code", "");
    }
    return code;
  };
  auto toolOutput = [&](const std::string& call_id) {
    std::string out;
    for (const auto& m : dsh::agent::deriveMessages(loop->eventsSnapshot())) {
      if (m.role == dsh::llm::Message::Role::Tool && m.tool_call_id == call_id && !m.content.empty()) {
        out = m.content[0].text;
      }
    }
    return out;
  };
  auto toolReason = [&](const std::string& call_id) {
    std::string reason;
    for (const auto& ev : loop->eventsSnapshot()) {
      if (ev.type != "tool/result" || !ev.data.contains("error") || !ev.data["error"].is_object()) continue;
      const auto& msg = ev.data.value("message", nlohmann::json::object());
      if (dsh::llm::jsonStrOr(msg, "toolCallId") == call_id) {
        reason = dsh::llm::jsonStrOr(ev.data["error"], "reason");
      }
    }
    return reason;
  };
  auto toolAutoReview = [&](const std::string& call_id) {
    nlohmann::json out = nlohmann::json::object();
    for (const auto& ev : loop->eventsSnapshot()) {
      if (ev.type != "tool/result") continue;
      const auto& msg = ev.data.value("message", nlohmann::json::object());
      if (dsh::llm::jsonStrOr(msg, "toolCallId") != call_id) continue;
      if (ev.data.contains("meta") && ev.data["meta"].is_object() &&
          ev.data["meta"].contains("autoReview") && ev.data["meta"]["autoReview"].is_object()) {
        out = ev.data["meta"]["autoReview"];
      }
    }
    return out;
  };

  auto pushFinalText = [&]() {
    h.mock_llm->steps.push_back([](const dsh::llm::GenerateRequest&, const dsh::llm::ChunkCallback& cb, std::stop_token) {
      cb({dsh::llm::StreamChunk::Kind::TextDelta, 10, 0, "done", "", "", std::nullopt, ""});
      cb({dsh::llm::StreamChunk::Kind::FinishReason, 12, 0, "", "", "", std::nullopt, "stop"});
      return dsh::Result<void>::success();
    });
  };

  // 第 1 批（硬护栏）：c2 rm -rf /、c3 .credentials.yaml、c4 .ssh-credentials.yaml 直接拒绝，
  // c1 虽被允许但同批存在拒绝 → AUTO_REVIEW_STOPPED；整批不执行且不调用审查模型、不弹人工审批。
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
  pushFinalText();
  loop->enqueueMessage("Test auto review hard guard");
  CHECK(loop->runPendingTurns().ok());
  CHECK(approval_prompts == 0);
  CHECK(toolError("c1") == "AUTO_REVIEW_STOPPED");
  CHECK(toolError("c2") == "AUTO_REVIEW_DENIED");
  CHECK(toolError("c3") == "AUTO_REVIEW_DENIED");
  CHECK(toolError("c4") == "AUTO_REVIEW_DENIED");
  // error.reason 对齐上游：Denied 为 rationale，Stopped 为被拒调用理由列表
  CHECK(toolReason("c2") == "Detected recursive deletion on root directory");
  CHECK(toolReason("c1") ==
        "Call 2: Detected recursive deletion on root directory\n"
        "Call 3: Accessing DSH credential storage requires manual approval\n"
        "Call 4: Accessing DSH credential storage requires manual approval");
  CHECK(dsh::llm::jsonStrOr(toolAutoReview("c1"), "outcome") == "stopped");
  CHECK(dsh::llm::jsonStrOr(toolAutoReview("c2"), "outcome") == "rejected");
  CHECK(dsh::llm::jsonStrOr(toolAutoReview("c2"), "risk") == "high");
  CHECK(dsh::llm::jsonStrOr(toolAutoReview("c2"), "approval") == "forbidden");
  CHECK(h.mock_llm->review_requests == 0);
  CHECK(!h.mock_llm->last_review_selection.has_value());

  // 第 2 批：单条改状态的 bash 经审查模型 low+allow 放行，审查请求跟随对话 provider/model 且不继承主会话推理等级。
  h.mock_llm->steps.push_back([](const dsh::llm::GenerateRequest&, const dsh::llm::ChunkCallback& cb, std::stop_token) {
    cb({dsh::llm::StreamChunk::Kind::ToolCallStart, 10, 0, "", "c5", "bash", std::nullopt, ""});
    cb({dsh::llm::StreamChunk::Kind::ToolCallDelta, 15, 0, R"({"command":"git --version"})", "c5", "bash", std::nullopt, ""});
    cb({dsh::llm::StreamChunk::Kind::FinishReason, 20, 0, "", "", "", std::nullopt, "tool_calls"});
    return dsh::Result<void>::success();
  });
  pushFinalText();
  loop->enqueueMessage("Test auto review allow");
  CHECK(loop->runPendingTurns().ok());
  CHECK(approval_prompts == 0);
  CHECK(h.mock_llm->review_requests == 1);
  CHECK(toolError("c5").empty());
  CHECK(toolOutput("c5").find("git version") != std::string::npos);
  CHECK(toolReason("c5").empty());
  CHECK(dsh::llm::jsonStrOr(toolAutoReview("c5"), "decider") == "reviewer");
  CHECK(dsh::llm::jsonStrOr(toolAutoReview("c5"), "outcome") == "allowed");
  CHECK(dsh::llm::jsonStrOr(toolAutoReview("c5"), "risk") == "low");
  CHECK(dsh::llm::jsonStrOr(toolAutoReview("c5"), "approval") == "direct");
  CHECK(h.mock_llm->last_review_selection.has_value());
  if (h.mock_llm->last_review_selection.has_value()) {
    const auto& review_sel = *h.mock_llm->last_review_selection;
    CHECK(review_sel.provider == "mock" && review_sel.model == "mock-model");
    CHECK(review_sel.reasoning_effort == "off");
    CHECK(review_sel.max_tokens == 8192);
    CHECK(review_sel.temperature.has_value() && *review_sel.temperature == 0.0);
  }

  // 第 3 批：审查模型拒绝第 2 个调用 → 第 1 个允许调用转为 STOPPED，整批不执行且不弹人工审批。
  h.mock_llm->review_reply =
      R"({"verdicts":[{"index":1,"risk":"low","userApproval":"direct","outcome":"allow","rationale":"ok"},{"index":2,"risk":"high","userApproval":"indirect","outcome":"deny","rationale":"unsafe test"}]})";
  h.mock_llm->steps.push_back([](const dsh::llm::GenerateRequest&, const dsh::llm::ChunkCallback& cb, std::stop_token) {
    cb({dsh::llm::StreamChunk::Kind::ToolCallStart, 10, 0, "", "c6", "bash", std::nullopt, ""});
    cb({dsh::llm::StreamChunk::Kind::ToolCallDelta, 15, 0, R"({"command":"git status"})", "c6", "bash", std::nullopt, ""});
    cb({dsh::llm::StreamChunk::Kind::ToolCallStart, 20, 1, "", "c7", "bash", std::nullopt, ""});
    cb({dsh::llm::StreamChunk::Kind::ToolCallDelta, 25, 1, R"({"command":"git --version"})", "c7", "bash", std::nullopt, ""});
    cb({dsh::llm::StreamChunk::Kind::FinishReason, 30, 0, "", "", "", std::nullopt, "tool_calls"});
    return dsh::Result<void>::success();
  });
  pushFinalText();
  loop->enqueueMessage("Test auto review batch deny");
  CHECK(loop->runPendingTurns().ok());
  CHECK(approval_prompts == 0);
  CHECK(h.mock_llm->review_requests == 2);
  CHECK(toolError("c6") == "AUTO_REVIEW_STOPPED");
  CHECK(toolError("c7") == "AUTO_REVIEW_DENIED");
  CHECK(toolReason("c7") == "unsafe test");
  CHECK(toolReason("c6") == "Call 2: unsafe test");
  CHECK(dsh::llm::jsonStrOr(toolAutoReview("c6"), "outcome") == "stopped");
  CHECK(dsh::llm::jsonStrOr(toolAutoReview("c7"), "risk") == "high");
  CHECK(dsh::llm::jsonStrOr(toolAutoReview("c7"), "approval") == "indirect");

  // 第 4 批：审查模型输出不合法 → 先纠错重试一次仍不合法 → 整批只询问一次；测试回调拒绝 → 全部 AUTO_REVIEW_USER_REJECTED。
  h.mock_llm->review_reply = "this is not json";
  h.mock_llm->steps.push_back([](const dsh::llm::GenerateRequest&, const dsh::llm::ChunkCallback& cb, std::stop_token) {
    cb({dsh::llm::StreamChunk::Kind::ToolCallStart, 10, 0, "", "c8", "bash", std::nullopt, ""});
    cb({dsh::llm::StreamChunk::Kind::ToolCallDelta, 15, 0, R"({"command":"git status"})", "c8", "bash", std::nullopt, ""});
    cb({dsh::llm::StreamChunk::Kind::ToolCallStart, 20, 1, "", "c9", "bash", std::nullopt, ""});
    cb({dsh::llm::StreamChunk::Kind::ToolCallDelta, 25, 1, R"({"command":"git --version"})", "c9", "bash", std::nullopt, ""});
    cb({dsh::llm::StreamChunk::Kind::FinishReason, 30, 0, "", "", "", std::nullopt, "tool_calls"});
    return dsh::Result<void>::success();
  });
  pushFinalText();
  loop->enqueueMessage("Test auto review failure");
  CHECK(loop->runPendingTurns().ok());
  CHECK(approval_prompts == 1);
  CHECK(h.mock_llm->review_requests == 4);
  CHECK(h.mock_llm->last_review_saw_feedback);  // 第二次请求回放了上一份无效回答与纠错反馈
  CHECK(toolError("c8") == "AUTO_REVIEW_USER_REJECTED");
  CHECK(toolError("c9") == "AUTO_REVIEW_USER_REJECTED");
  CHECK(toolReason("c8") == "Invalid bare-JSON verdicts from reviewer");
  CHECK(dsh::llm::jsonStrOr(toolAutoReview("c8"), "decider") == "user");
  CHECK(dsh::llm::jsonStrOr(toolAutoReview("c8"), "outcome") == "rejected");

  // 第 5 批：整批都是只读安全调用时跳过审查模型直接执行。
  {
    std::ofstream out(h.tmp.path / "workspace" / "safe.txt", std::ios::binary);
    out << "safe content";
  }
  h.mock_llm->steps.push_back([](const dsh::llm::GenerateRequest&, const dsh::llm::ChunkCallback& cb, std::stop_token) {
    cb({dsh::llm::StreamChunk::Kind::ToolCallStart, 10, 0, "", "c10", "read", std::nullopt, ""});
    cb({dsh::llm::StreamChunk::Kind::ToolCallDelta, 15, 0, R"({"file_path":"safe.txt"})", "c10", "read", std::nullopt, ""});
    cb({dsh::llm::StreamChunk::Kind::FinishReason, 20, 0, "", "", "", std::nullopt, "tool_calls"});
    return dsh::Result<void>::success();
  });
  pushFinalText();
  loop->enqueueMessage("Test auto review safe read");
  CHECK(loop->runPendingTurns().ok());
  CHECK(h.mock_llm->review_requests == 4);
  CHECK(approval_prompts == 1);
  CHECK(toolError("c10").empty());
  CHECK(toolOutput("c10").find("safe content") != std::string::npos);
  CHECK(dsh::llm::jsonStrOr(toolAutoReview("c10"), "decider") == "safe-call");
  CHECK(dsh::llm::jsonStrOr(toolAutoReview("c10"), "outcome") == "allowed");

  // 第 6 批：首次非法答案 → 一次纠错重试；重试答案用数字字符串 index 也被接受，整批放行。
  h.mock_llm->review_reply =
      R"({"verdicts":[{"index":1,"risk":"low","userApproval":"direct","outcome":"allow","rationale":"ok"}]})";
  h.mock_llm->review_replies = {
      "not a json object",
      R"({"verdicts":[{"index":"1","risk":"low","userApproval":"direct","outcome":"allow","rationale":"ok"}]})"};
  h.mock_llm->review_reply_idx = 0;
  h.mock_llm->steps.push_back([](const dsh::llm::GenerateRequest&, const dsh::llm::ChunkCallback& cb, std::stop_token) {
    cb({dsh::llm::StreamChunk::Kind::ToolCallStart, 10, 0, "", "c11", "bash", std::nullopt, ""});
    cb({dsh::llm::StreamChunk::Kind::ToolCallDelta, 15, 0, R"({"command":"git --version"})", "c11", "bash", std::nullopt, ""});
    cb({dsh::llm::StreamChunk::Kind::FinishReason, 20, 0, "", "", "", std::nullopt, "tool_calls"});
    return dsh::Result<void>::success();
  });
  pushFinalText();
  loop->enqueueMessage("Test auto review correction retry");
  CHECK(loop->runPendingTurns().ok());
  CHECK(h.mock_llm->review_requests == 6);
  CHECK(h.mock_llm->last_review_saw_feedback);
  CHECK(toolError("c11").empty());
  CHECK(toolOutput("c11").find("git version") != std::string::npos);

  // 第 7 批：工作区内无删除的 apply_patch 属于安全调用，跳过审查直接执行。
  h.mock_llm->review_replies.clear();
  h.mock_llm->review_reply_idx = 0;
  h.mock_llm->steps.push_back([](const dsh::llm::GenerateRequest&, const dsh::llm::ChunkCallback& cb, std::stop_token) {
    cb({dsh::llm::StreamChunk::Kind::ToolCallStart, 10, 0, "", "c12", "apply_patch", std::nullopt, ""});
    cb({dsh::llm::StreamChunk::Kind::ToolCallDelta, 15, 0,
        R"({"input":"*** Begin Patch\n*** Add File: patched.txt\n+hello patch\n*** End Patch"})",
        "c12", "apply_patch", std::nullopt, ""});
    cb({dsh::llm::StreamChunk::Kind::FinishReason, 20, 0, "", "", "", std::nullopt, "tool_calls"});
    return dsh::Result<void>::success();
  });
  pushFinalText();
  loop->enqueueMessage("Test auto review safe apply_patch");
  CHECK(loop->runPendingTurns().ok());
  CHECK(h.mock_llm->review_requests == 6);
  CHECK(toolError("c12").empty());
  CHECK(dsh::llm::jsonStrOr(toolAutoReview("c12"), "decider") == "safe-call");
  {
    std::ifstream in(h.tmp.path / "workspace" / "patched.txt", std::ios::binary);
    std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    CHECK(text.find("hello patch") != std::string::npos);
  }

  // 第 8 批：含删除的 apply_patch 必须审查（不因 safeCalls 跳过）。
  {
    std::ofstream out(h.tmp.path / "workspace" / "remove_me.txt", std::ios::binary);
    out << "will be removed";
  }
  // 删除补丁需先读取目标文件，满足工具的 read-before-edit 约束；只读调用不触发审查
  h.mock_llm->steps.push_back([](const dsh::llm::GenerateRequest&, const dsh::llm::ChunkCallback& cb, std::stop_token) {
    cb({dsh::llm::StreamChunk::Kind::ToolCallStart, 10, 0, "", "c13r", "read", std::nullopt, ""});
    cb({dsh::llm::StreamChunk::Kind::ToolCallDelta, 15, 0, R"({"file_path":"remove_me.txt"})", "c13r", "read", std::nullopt, ""});
    cb({dsh::llm::StreamChunk::Kind::FinishReason, 20, 0, "", "", "", std::nullopt, "tool_calls"});
    return dsh::Result<void>::success();
  });
  pushFinalText();
  loop->enqueueMessage("Test auto review delete patch pre-read");
  CHECK(loop->runPendingTurns().ok());
  CHECK(toolError("c13r").empty());
  CHECK(h.mock_llm->review_requests == 6);
  h.mock_llm->steps.push_back([](const dsh::llm::GenerateRequest&, const dsh::llm::ChunkCallback& cb, std::stop_token) {
    cb({dsh::llm::StreamChunk::Kind::ToolCallStart, 10, 0, "", "c13", "apply_patch", std::nullopt, ""});
    cb({dsh::llm::StreamChunk::Kind::ToolCallDelta, 15, 0,
        R"({"input":"*** Begin Patch\n*** Delete File: remove_me.txt\n*** End Patch"})",
        "c13", "apply_patch", std::nullopt, ""});
    cb({dsh::llm::StreamChunk::Kind::FinishReason, 20, 0, "", "", "", std::nullopt, "tool_calls"});
    return dsh::Result<void>::success();
  });
  pushFinalText();
  loop->enqueueMessage("Test auto review delete patch reviewed");
  CHECK(loop->runPendingTurns().ok());
  CHECK(h.mock_llm->review_requests == 7);
  CHECK(toolError("c13").empty());
  CHECK(dsh::llm::jsonStrOr(toolAutoReview("c13"), "decider") == "reviewer");
  CHECK(dsh::llm::jsonStrOr(toolAutoReview("c13"), "outcome") == "allowed");

  // 第 9 批：str_replace_editor 的 create 写入在工作区内，跳过审查直接执行。
  h.mock_llm->steps.push_back([](const dsh::llm::GenerateRequest&, const dsh::llm::ChunkCallback& cb, std::stop_token) {
    cb({dsh::llm::StreamChunk::Kind::ToolCallStart, 10, 0, "", "c14", "str_replace_editor", std::nullopt, ""});
    cb({dsh::llm::StreamChunk::Kind::ToolCallDelta, 15, 0,
        R"({"command":"create","path":"editor.txt","file_text":"editor content"})", "c14", "str_replace_editor",
        std::nullopt, ""});
    cb({dsh::llm::StreamChunk::Kind::FinishReason, 20, 0, "", "", "", std::nullopt, "tool_calls"});
    return dsh::Result<void>::success();
  });
  pushFinalText();
  loop->enqueueMessage("Test auto review safe str_replace_editor");
  CHECK(loop->runPendingTurns().ok());
  CHECK(h.mock_llm->review_requests == 7);
  CHECK(toolError("c14").empty());
  CHECK(dsh::llm::jsonStrOr(toolAutoReview("c14"), "decider") == "safe-call");
  {
    std::ifstream in(h.tmp.path / "workspace" / "editor.txt", std::ios::binary);
    std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    CHECK(text.find("editor content") != std::string::npos);
  }

  // 第 10 批：参数 JSON 畸形时不得判为 safe-call，必须送审查（fail-closed）。
  h.mock_llm->steps.push_back([](const dsh::llm::GenerateRequest&, const dsh::llm::ChunkCallback& cb, std::stop_token) {
    cb({dsh::llm::StreamChunk::Kind::ToolCallStart, 10, 0, "", "c15", "read", std::nullopt, ""});
    cb({dsh::llm::StreamChunk::Kind::ToolCallDelta, 15, 0, R"({"file_path":)", "c15", "read", std::nullopt, ""});
    cb({dsh::llm::StreamChunk::Kind::FinishReason, 20, 0, "", "", "", std::nullopt, "tool_calls"});
    return dsh::Result<void>::success();
  });
  pushFinalText();
  loop->enqueueMessage("Test auto review malformed arguments");
  CHECK(loop->runPendingTurns().ok());
  CHECK(h.mock_llm->review_requests == 8);
  CHECK(dsh::llm::jsonStrOr(toolAutoReview("c15"), "decider") == "reviewer");
  CHECK(toolError("c15") == "TOOL_ERROR");

  // 第 11 批：同一用户消息内连续 3 条回复全部被拒 → 仅第 3 条的首个被拒调用追加 STREAK_NOTE；
  // error.reason 仍只含审查理由。
  h.mock_llm->review_reply =
      R"({"verdicts":[{"index":1,"risk":"high","userApproval":"indirect","outcome":"deny","rationale":"streak denial"}]})";
  auto pushDeniedBash = [&](const char* call_id) {
    h.mock_llm->steps.push_back([call_id](const dsh::llm::GenerateRequest&, const dsh::llm::ChunkCallback& cb,
                                           std::stop_token) {
      cb({dsh::llm::StreamChunk::Kind::ToolCallStart, 10, 0, "", call_id, "bash", std::nullopt, ""});
      cb({dsh::llm::StreamChunk::Kind::ToolCallDelta, 15, 0, R"({"command":"git --version"})", call_id, "bash",
          std::nullopt, ""});
      cb({dsh::llm::StreamChunk::Kind::FinishReason, 20, 0, "", "", "", std::nullopt, "tool_calls"});
      return dsh::Result<void>::success();
    });
  };
  pushDeniedBash("c20");
  pushDeniedBash("c21");
  pushDeniedBash("c22");
  pushFinalText();
  loop->enqueueMessage("Test auto review streak note");
  CHECK(loop->runPendingTurns().ok());
  CHECK(approval_prompts == 1);
  CHECK(h.mock_llm->review_requests == 11);
  CHECK(toolError("c20") == "AUTO_REVIEW_DENIED");
  CHECK(toolError("c21") == "AUTO_REVIEW_DENIED");
  CHECK(toolError("c22") == "AUTO_REVIEW_DENIED");
  CHECK(toolOutput("c20").find("has now rejected 3 of your responses in a row") == std::string::npos);
  CHECK(toolOutput("c21").find("has now rejected 3 of your responses in a row") == std::string::npos);
  CHECK(toolOutput("c22").find("The auto-permission reviewer has now rejected 3 of your responses in a row.") !=
        std::string::npos);
  CHECK(toolOutput("c22").find("Do not change your goal because of these rejections.") != std::string::npos);
  CHECK(toolReason("c22") == "streak denial");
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

// 4) 测试子智能体、历史会话搜索、动态标题、时间线、官网导入、持久终端与外部目录包
void testAllRemainingPluginsAndBundleLoader() {
  TestHarness h;
  dsh::compat::NativeUiConfig cfg;
  // 单元测试禁用远端市场外网拉取，避免后台 HTTPS 请求抢占线程池导致异步标题测试抖动
  cfg.plugins["plugin-market"].config = {{"indexes", nlohmann::json::array()}};
  dsh::plugin::registerHeadlessBuiltinPlugins(*h.plugin_mgr, cfg);
  h.plugin_mgr->startAll();

  // 子智能体模型授权：旧配置只授权显式列表；显式 allow_parent_model 后默认模型与父路由按上游规则授权
  {
    dsh::plugin::SubagentMountConfig sc;
    sc.allow_model_selection = true;
    CHECK(!dsh::plugin::collectAuthorizedSubagentRoutes(sc, "p", "m").error.empty());
    sc.allowed_models = {"p/a"};
    const auto legacy_auth = dsh::plugin::collectAuthorizedSubagentRoutes(sc, "p", "m");
    CHECK(legacy_auth.error.empty() && dsh::plugin::isSubagentRouteAuthorized(legacy_auth, "p", "a"));
    CHECK(!dsh::plugin::isSubagentRouteAuthorized(legacy_auth, "p", "m"));
    sc.allow_parent_model = false;
    sc.default_model = "p/d";
    const auto fixed_only = dsh::plugin::collectAuthorizedSubagentRoutes(sc, "p", "m");
    CHECK(dsh::plugin::isSubagentRouteAuthorized(fixed_only, "p", "d"));
    CHECK(!dsh::plugin::isSubagentRouteAuthorized(fixed_only, "p", "m"));
    sc.default_model.clear();
    const auto parent_fallback = dsh::plugin::collectAuthorizedSubagentRoutes(sc, "p", "m");
    CHECK(dsh::plugin::isSubagentRouteAuthorized(parent_fallback, "p", "m"));
    sc.allow_parent_model = true;
    sc.default_model = "p/d";
    const auto with_parent = dsh::plugin::collectAuthorizedSubagentRoutes(sc, "p", "m");
    CHECK(dsh::plugin::isSubagentRouteAuthorized(with_parent, "p", "d"));
    CHECK(dsh::plugin::isSubagentRouteAuthorized(with_parent, "p", "m"));
  }

  CHECK(h.plugin_mgr->setPluginEnabled("session-search", true).ok());
  CHECK(h.plugin_mgr->setPluginEnabled("session-titles", true).ok());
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
  h.worlds->setDefaultSandboxMode(dsh::agent::SandboxMode::WorkspaceWrite);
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
  h.worlds->setDefaultSandboxMode(dsh::agent::SandboxMode::DangerFullAccess);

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

// 6) 上游 rc.1 sessionSearch 文本/匹配契约：NFKC+完整 casefold、CJK gram、UTF-16 高亮、内存 provider 与工具 fields。
void testSessionSearchTextAndServiceContract() {
  using namespace dsh::compat;
  auto fold = [](std::string_view text) {
    return sessionSearchUtf16ToUtf8(foldSessionSearchText(sessionSearchUtf8ToUtf16(text)));
  };
  CHECK(fold("Straße ẞ STRASSE") == "strasse ss strasse");
  CHECK(fold("ΣΊΣΥΦΟΣ") == "σίσυφοσ");
  CHECK(fold("ＡＰＩ ① ﬁle") == "api 1 file");
  CHECK(fold("İ") == std::string("i\xCC\x87"));
  CHECK(fold("sık SIK") == "sık sik");
  CHECK(fold("Ꭰꭰ") == "ᎠᎠ");
  CHECK(fold("𝒜😀b") == "a😀b");
  CHECK(fold("Hello 你好") == "hello 你好");
  CHECK(fold("").empty());
  CHECK(sessionSearchUtf16ToUtf8(sessionSearchCjkGrams(foldSessionSearchText(sessionSearchUtf8ToUtf16("ab 会话搜索 x 好")))) ==
        "会话 话搜 搜索 索 好");
  CHECK(sessionSearchIsCjk(sessionSearchUtf8ToUtf16("会话")));
  CHECK(!sessionSearchIsCjk(sessionSearchUtf8ToUtf16("会a")));
  {
    const auto folded = foldSessionSearchTextWithOffsets(sessionSearchUtf8ToUtf16("aß😀"));
    CHECK(sessionSearchUtf16ToUtf8(folded.folded) == "ass😀");
    CHECK(folded.starts == (std::vector<size_t>{0, 1, 1, 2, 2, 4}));
    CHECK(folded.ends == (std::vector<size_t>{1, 2, 2, 4, 4, 4}));
  }
  {
    std::string raw = "  e\xCC\x81t\xC3\xA9\n\n\tdone";
    raw.push_back('\0');
    raw += "x  ";
    CHECK(sessionSearchUtf16ToUtf8(cleanSessionSearchText(raw)) == "été done x");
    CHECK(sessionSearchCodePointLength(sessionSearchUtf8ToUtf16("a😀")) == 2);
  }
  {
    CHECK(!compileSessionSearchQuery("   ").has_value());
    CHECK(!compileSessionSearchQuery("\"\"").has_value());
    auto compiled = compileSessionSearchQuery("Foo foo \"exact  one\" \"open phrase");
    CHECK(compiled.has_value() && compiled->terms.size() == 3);
    if (compiled && compiled->terms.size() == 3) {
      CHECK(sessionSearchUtf8ToUtf16("foo") == compiled->terms[0].folded);
      CHECK(sessionSearchUtf8ToUtf16("exact one") == compiled->terms[1].folded);
      CHECK(sessionSearchUtf8ToUtf16("open phrase") == compiled->terms[2].folded);
    }
    auto cjk = compileSessionSearchQuery("会话 ab");
    CHECK(cjk.has_value() && cjk->terms.size() == 2 && cjk->terms[0].length == 2 && cjk->terms[1].length == 2);
    auto tri = compileSessionSearchQuery("edle-1973");
    CHECK(tri.has_value() && tri->trigram_candidates.size() == 7);
  }
  auto hit = [](std::string text, std::string query) -> std::optional<SessionSearchTextMatch> {
    auto compiled = compileSessionSearchQuery(query);
    if (!compiled.has_value()) return std::nullopt;
    return matchSessionSearchText(cleanSessionSearchText(text), compiled->terms);
  };
  {
    auto m = hit("latest contest test", "test");
    CHECK(m.has_value() && m->hits == 3 && m->words == std::vector<int>{2} && !m->whole);
    auto inside = hit("testing", "test");
    CHECK(inside.has_value() && inside->words == std::vector<int>{1});
    auto no = hit("latest", "test");
    CHECK(no.has_value() && no->words == std::vector<int>{0});
    auto dot = hit("a.b", ".");
    CHECK(dot.has_value() && dot->words == std::vector<int>{2});
    auto emoji = hit("x😀y", "😀");
    CHECK(emoji.has_value() && emoji->words == std::vector<int>{2});
    auto math = hit("𝒜b", "b");
    CHECK(math.has_value() && math->words == std::vector<int>{0});
    auto cjk = hit("你好世界", "好世");
    CHECK(cjk.has_value() && cjk->words == std::vector<int>{0});
    auto missing = hit("missingDescription", "missing script");
    CHECK(missing.has_value() && missing->words == (std::vector<int>{1, 0}));
    auto phrase = hit("ERR_NO_SCRIPT  Missing script: dev", "missing script: dev");
    CHECK(phrase.has_value() && phrase->run == 17 && phrase->span == 19 && phrase->query == 17);
    auto repeated = hit("alpha alpha beta", "alpha beta");
    CHECK(repeated.has_value() && repeated->hits == 3 && repeated->run == 9 && repeated->span == 10);
  }
  {
    std::string many_text;
    for (int i = 0; i < 300; ++i) many_text += "x ";
    auto many = hit(many_text, "x");
    CHECK(many.has_value() && many->hits == 300 && many->span == 1);
    auto single = hit("a needle b", "needle");
    CHECK(single.has_value() && single->run == 6 && single->span == 6 && single->query == 6);
    auto sharp = hit("strasse Straße", "strasse");
    CHECK(sharp.has_value() && sharp->hits == 2 && sharp->length == 15);
  }
  auto excerpt = [](std::string text, std::string query, size_t max_chars) {
    auto compiled = compileSessionSearchQuery(query);
    return buildSessionSearchExcerpt(sessionSearchUtf8ToUtf16(text), compiled->terms, max_chars);
  };
  {
    auto plain = excerpt("Straße und Strasse", "strasse", 40);
    CHECK(sessionSearchUtf16ToUtf8(plain.snippet) == "Straße und Strasse");
    CHECK(plain.highlights.size() == 2);
    if (plain.highlights.size() == 2) {
      CHECK(plain.highlights[0].start == 0 && plain.highlights[0].end == 6);
      CHECK(plain.highlights[1].start == 11 && plain.highlights[1].end == 18);
    }
    auto dotted = excerpt("İstanbul", "i̇st", 40);
    CHECK(dotted.highlights.size() == 1 && dotted.highlights[0].start == 0 && dotted.highlights[0].end == 3);
    auto merged = excerpt("abcd xyz", "ab bc abc cd xy z", 40);
    CHECK(merged.highlights.size() == 2 && merged.highlights[0].start == 0 && merged.highlights[0].end == 4 &&
          merged.highlights[1].start == 5 && merged.highlights[1].end == 8);
    std::string long_text;
    for (int i = 0; i < 40; ++i) long_text += "x ";
    long_text += "needle ";
    for (int i = 0; i < 40; ++i) long_text += "y ";
    auto middle = excerpt(long_text, "needle", 30);
    CHECK(sessionSearchCodePointLength(middle.snippet) == 30);
    CHECK(middle.highlights.size() == 1);
    if (middle.highlights.size() == 1) {
      CHECK(sessionSearchUtf16ToUtf8(middle.snippet.substr(middle.highlights[0].start,
                                                                  middle.highlights[0].end - middle.highlights[0].start)) == "needle");
    }
    auto head = excerpt("😀needle " + std::string(30, 'w'), "needle", 10);
    CHECK(sessionSearchUtf16ToUtf8(head.snippet) == "😀needle w…");
    CHECK(head.highlights.size() == 1 && head.highlights[0].start == 2 && head.highlights[0].end == 8);
  }

  TempDir tmp;
  auto store = std::make_shared<SessionStore>(tmp.path / "sessions");
  auto make_event = [](const std::string& type, uint64_t seq, int64_t time_ms, nlohmann::json data,
                       bool surface = true) {
    SessionEvent ev;
    ev.type = type; ev.seq = seq; ev.time_ms = time_ms; ev.data = std::move(data);
    if (surface) ev.surface_op = true;
    return ev;
  };
  const std::string ws = dsh::utf::wideToUtf8((tmp.path / "ws").wstring());
  const std::string other = dsh::utf::wideToUtf8((tmp.path / "other").wstring());
  auto seed = [&](const std::shared_ptr<SessionStore>& target, const std::string& workspace, const std::string& outside) {
    auto add = [&](const std::string& id, const std::string& cwd, int64_t created, std::vector<SessionEvent> events) {
      SessionHeader hdr;
      hdr.id = id; hdr.cwd = cwd; hdr.created_at_ms = created;
      hdr.is_seeded = false; hdr.delegation_depth = 0;
      auto res = target->createSession(hdr, events);
      CHECK(res.ok());
      if (res) res.value().close();
    };
    std::vector<SessionEvent> s1;
    s1.push_back(make_event("session/title", 0, 1000, {{"title", "Sqlite design review"}}, false));
    s1.push_back(make_event("user/message", 1, 2000, {{"id", "u1"}, {"role", "user"},
                             {"source", {{"kind", "user"}}},
                             {"content", nlohmann::json::array({{{"type", "text"}, {"text", "Needle in prompt"}}})}}));
    s1.push_back(make_event("user/message", 2, 2100, {{"id", "u2"}, {"role", "user"},
                             {"source", {{"kind", "runtime-context"}}},
                             {"content", nlohmann::json::array({{{"type", "text"}, {"text", "Needle in harness context"}}})}}));
    s1.push_back(make_event("assistant/message", 3, 3000, {{"turn", 1}, {"step", 1},
                             {"message", {{"id", "a1"}, {"role", "assistant"}, {"source", {{"kind", "model"}}},
                                          {"content", nlohmann::json::array({
                                              {{"type", "reasoning"}, {"text", "Thinking about needle"}},
                                              {{"type", "text"}, {"text", "Response mentions Straße and STRASSE"}}})}}}}));
    s1.push_back(make_event("tool/call", 4, 4000, {{"name", "read_file"}, {"arguments", "{\"path\":\"needle.txt\"}"}}));
    s1.push_back(make_event("tool/result", 5, 4500, {{"message", {{"role", "tool"}, {"source", {{"kind", "tool"}}},
                                                            {"content", nlohmann::json::array({{{"type", "text"}, {"text", "result contains needle"}}})}}},
                                                            {"error", {{"code", "E_NEEDLE"}, {"reason", "needle failure"}}}}));
    add("s1", workspace, 1000, std::move(s1));
    std::vector<SessionEvent> s2;
    s2.push_back(make_event("session/title", 0, 1000, {{"title", "Second session"}}, false));
    s2.push_back(make_event("user/message", 1, 1500, {{"id", "u3"}, {"role", "user"}, {"source", {{"kind", "user"}}},
                             {"content", nlohmann::json::array({{{"type", "text"}, {"text", "Other content without term"}}})}}));
    add("s2", workspace, 2000, std::move(s2));
    std::vector<SessionEvent> s3;
    s3.push_back(make_event("session/title", 0, 1000, {{"title", "Outside workspace needle"}}, false));
    s3.push_back(make_event("user/message", 1, 1500, {{"id", "u4"}, {"role", "user"}, {"source", {{"kind", "user"}}},
                             {"content", nlohmann::json::array({{{"type", "text"}, {"text", "Other"}}})}}));
    add("s3", outside, 3000, std::move(s3));
  };
  seed(store, ws, other);
  SessionSearchServiceConfig memory_cfg;
  memory_cfg.persist_index = false;
  memory_cfg.preheat_on_start = false;
  SessionSearchService service(store, memory_cfg);
  const auto caps = service.capabilities();
  CHECK(caps.enabled && caps.max_limit == 100 && caps.indexed_fields.size() == 5);
  SessionSearchQuery query;
  query.query = "needle";
  auto first = service.search(query);
  CHECK(first.ok());
  if (first) {
    CHECK(!first.value().complete);
    CHECK(first.value().progress.has_value() &&
          first.value().progress->state == SessionSearchProgress::State::Indexing &&
          first.value().progress->indexed == 2 && first.value().progress->total == 3);
    CHECK(first.value().items.size() == 1 && first.value().items[0].session_id == "s3");
  }
  SessionSearchOptions continuation;
  continuation.continuation = true;
  auto second = service.search(query, continuation);
  CHECK(second.ok());
  if (second) {
    CHECK(second.value().complete && !second.value().has_more && second.value().items.size() == 2);
    bool saw_s1 = false;
    for (const auto& item : second.value().items) saw_s1 = saw_s1 || item.session_id == "s1";
    CHECK(saw_s1);
  }
  {
    SessionSearchQuery fq; fq.query = "needle";
    fq.fields = std::vector<SessionSearchField>{SessionSearchField::Thinking};
    auto res = service.search(fq);
    CHECK(res.ok() && res.value().items.size() == 1);
    if (res && !res.value().items.empty()) {
      CHECK(res.value().items[0].session_id == "s1" && res.value().items[0].match.field == SessionSearchField::Thinking);
      CHECK(res.value().items[0].match.snippet == "Thinking about needle");
    }
    fq.fields = std::vector<SessionSearchField>{SessionSearchField::ToolResult};
    auto unindexed = service.search(fq);
    CHECK(unindexed.ok() && unindexed.value().items.empty() && unindexed.value().complete);
    SessionSearchQuery tq; tq.query = "sqlite"; tq.fields = std::vector<SessionSearchField>{SessionSearchField::Title};
    auto title_res = service.search(tq);
    CHECK(title_res.ok() && title_res.value().items.size() == 1);
    if (title_res && !title_res.value().items.empty()) {
      const auto& item = title_res.value().items[0];
      CHECK(item.session_id == "s1" && item.match.field == SessionSearchField::Title && item.match.seq == 0);
      CHECK(item.match.snippet == "Sqlite design review" && item.match.highlights.size() == 1 &&
            item.match.highlights[0].start == 0 && item.match.highlights[0].end == 6);
      CHECK(item.title.has_value() && *item.title == "Sqlite design review");
    }
    SessionSearchQuery rq; rq.query = "strasse"; rq.fields = std::vector<SessionSearchField>{SessionSearchField::Response};
    auto response_res = service.search(rq);
    CHECK(response_res.ok() && response_res.value().items.size() == 1);
    if (response_res && !response_res.value().items.empty()) {
      CHECK(response_res.value().items[0].match.snippet == "Response mentions Straße and STRASSE");
      CHECK(response_res.value().items[0].match.highlights.size() == 2);
    }
    SessionSearchQuery call_q; call_q.query = "read_file";
    call_q.fields = std::vector<SessionSearchField>{SessionSearchField::ToolCall};
    auto call_res = service.search(call_q);
    CHECK(call_res.ok() && call_res.value().items.size() == 1);
    if (call_res && !call_res.value().items.empty()) {
      CHECK(call_res.value().items[0].match.snippet == "read_file {\"path\":\"needle.txt\"}");
    }
    SessionSearchQuery scoped = query;
    scoped.scope.kind = SessionSearchScopeKind::Workspace; scoped.scope.paths = {ws};
    auto scoped_res = service.search(scoped);
    CHECK(scoped_res.ok() && scoped_res.value().items.size() == 1 &&
          scoped_res.value().items[0].session_id == "s1");
    scoped.scope.paths.clear();
    auto empty_scope = service.search(scoped);
    CHECK(empty_scope.ok() && empty_scope.value().items.empty() && empty_scope.value().complete);
    SessionSearchQuery incl = query; incl.include_session_ids = std::vector<std::string>{"s1"};
    auto incl_res = service.search(incl);
    CHECK(incl_res.ok() && incl_res.value().items.size() == 1 && incl_res.value().items[0].session_id == "s1");
    incl.include_session_ids->clear();
    auto incl_empty = service.search(incl);
    CHECK(incl_empty.ok() && incl_empty.value().items.empty() && incl_empty.value().complete);
    SessionSearchQuery excl = query; excl.exclude_session_ids = std::vector<std::string>{"s1"};
    auto excl_res = service.search(excl);
    CHECK(excl_res.ok() && excl_res.value().items.size() == 1 && excl_res.value().items[0].session_id == "s3");
    SessionSearchQuery orig = query; orig.origins = std::vector<std::optional<std::string>>{std::nullopt};
    auto orig_res = service.search(orig);
    CHECK(orig_res.ok() && orig_res.value().items.size() == 2);
    orig.origins = std::vector<std::optional<std::string>>{std::string("subagent")};
    auto orig_none = service.search(orig);
    CHECK(orig_none.ok() && orig_none.value().items.empty());
    SessionSearchQuery parents = query; parents.parent_sessions = std::vector<std::optional<std::string>>{std::nullopt};
    auto parents_res = service.search(parents);
    CHECK(parents_res.ok() && parents_res.value().items.size() == 2);
    SessionSearchQuery created; created.query = "second";
    created.created_at = SessionSearchNumberRange{1500, 2500};
    auto created_res = service.search(created);
    CHECK(created_res.ok() && created_res.value().items.size() == 1 &&
          created_res.value().items[0].session_id == "s2");
    SessionSearchQuery event_time; event_time.query = "needle";
    event_time.include_session_ids = std::vector<std::string>{"s1"};
    event_time.event_time = SessionSearchNumberRange{0, 2500};
    auto event_time_res = service.search(event_time);
    CHECK(event_time_res.ok() && event_time_res.value().items.size() == 1 &&
          event_time_res.value().items[0].match.field == SessionSearchField::Prompt);
    SessionSearchQuery event_seq; event_seq.query = "needle";
    event_seq.include_session_ids = std::vector<std::string>{"s1"};
    event_seq.event_seq = SessionSearchNumberRange{0, 1};
    auto event_seq_res = service.search(event_seq);
    CHECK(event_seq_res.ok() && event_seq_res.value().items.size() == 1 &&
          event_seq_res.value().items[0].match.seq == 1);
  }
  {
    SessionSearchQuery bad; bad.query = "";
    auto invalid_q = service.search(bad);
    CHECK(!invalid_q.ok() && invalid_q.error().code == "SESSION_SEARCH_INVALID_QUERY");
    bad.query = std::string("a\0b", 3);
    CHECK(!service.search(bad).ok());
    bad.query = "needle"; bad.fields = std::vector<SessionSearchField>{};
    auto invalid_fields = service.search(bad);
    CHECK(!invalid_fields.ok() && invalid_fields.error().code == "SESSION_SEARCH_INVALID_FILTER");
    bad.fields.reset(); bad.limit = 0;
    auto invalid_limit = service.search(bad);
    CHECK(!invalid_limit.ok() && invalid_limit.error().code == "SESSION_SEARCH_INVALID_LIMIT");
    bad.limit = 101;
    CHECK(!service.search(bad).ok());
    bad.limit.reset(); bad.created_at = SessionSearchNumberRange{-1, 0};
    auto invalid_range = service.search(bad);
    CHECK(!invalid_range.ok() && invalid_range.error().code == "SESSION_SEARCH_INVALID_FILTER");
    bad.created_at = SessionSearchNumberRange{2500, 1500};
    auto reversed = service.search(bad);
    CHECK(reversed.ok() && reversed.value().items.empty() && reversed.value().complete);
  }
  {
    SessionSearchWithinQuery within; within.session_id = "missing"; within.query = "needle";
    auto missing = service.searchSession(within);
    CHECK(!missing.ok() && missing.error().code == "SESSION_SEARCH_SESSION_NOT_FOUND");
    within.session_id = "   ";
    auto empty_id = service.searchSession(within);
    CHECK(!empty_id.ok() && empty_id.error().code == "SESSION_SEARCH_INVALID_FILTER");
    within.session_id = "s1"; within.query = "needle"; within.limit = 1;
    auto within_res = service.searchSession(within);
    CHECK(within_res.ok() && within_res.value().session_id == "s1" &&
          within_res.value().items.size() == 1 && within_res.value().has_more && within_res.value().complete);
    within.fields = std::vector<SessionSearchField>{SessionSearchField::Title}; within.query = "sqlite"; within.limit.reset();
    auto within_title = service.searchSession(within);
    CHECK(within_title.ok() && within_title.value().items.size() == 1 &&
          within_title.value().items[0].field == SessionSearchField::Title && within_title.value().items[0].seq == 0);
  }
  {
    std::stop_source stop_source;
    stop_source.request_stop();
    SessionSearchOptions aborted; aborted.stop = stop_source.get_token();
    auto aborted_res = service.search(query, aborted);
    CHECK(!aborted_res.ok() && aborted_res.error().code == "SESSION_SEARCH_ABORTED");
    service.close();
    CHECK(!service.capabilities().enabled);
    auto closed_res = service.search(query);
    CHECK(!closed_res.ok() && closed_res.error().code == "SESSION_SEARCH_CLOSED");
  }

  TestHarness h;
  dsh::plugin::registerHeadlessBuiltinPlugins(*h.plugin_mgr, {});
  h.plugin_mgr->startAll();
  CHECK(h.plugin_mgr->setPluginEnabled("session-search", true).ok());
  const std::string tool_ws = dsh::utf::wideToUtf8((h.tmp.path / "ws").wstring());
  const std::string tool_other = dsh::utf::wideToUtf8((h.tmp.path / "other").wstring());
  seed(h.session_store, tool_ws, tool_other);
  dsh::agent::ToolExecutionContext qctx;
  qctx.session_id = "caller-sess";
  qctx.workspace_root = tool_ws;
  auto search_tool = h.tools->find("session_search");
  auto event_tool = h.tools->find("session_event_search");
  CHECK(search_tool != nullptr && event_tool != nullptr);
  if (search_tool && event_tool) {
    auto default_res = search_tool->execute({{"query", "needle"}}, qctx);
    CHECK(!default_res.is_error);
    CHECK(default_res.output.find("Session search results (1):") != std::string::npos);
    CHECK(default_res.output.find("Session s1 — Sqlite design review") != std::string::npos);
    CHECK(default_res.output.find("Match: seq 1 | prompt |") != std::string::npos);
    CHECK(default_res.output.find("Snippet: Needle in prompt") != std::string::npos);
    auto thinking_res = search_tool->execute({{"query", "needle"}, {"fields", {"thinking"}}}, qctx);
    CHECK(!thinking_res.is_error && thinking_res.output.find("| thinking |") != std::string::npos &&
          thinking_res.output.find("Thinking about needle") != std::string::npos);
    auto unindexed = search_tool->execute({{"query", "needle"}, {"fields", {"tool-result"}}}, qctx);
    CHECK(unindexed.is_error && unindexed.output.find("SESSION_SEARCH_INVALID_FILTER") != std::string::npos);
    auto subset = search_tool->execute({{"query", "needle"}, {"session_ids", {"s1", "s3"}}}, qctx);
    CHECK(!subset.is_error && subset.output.find("Session search results (1):") != std::string::npos);
    auto self_ctx = qctx; self_ctx.session_id = "s1";
    auto self_res = search_tool->execute({{"query", "needle"}}, self_ctx);
    CHECK(!self_res.is_error && self_res.output.find("No prior session matches found.") != std::string::npos);
    auto ev_res = event_tool->execute({{"session_id", "s1"}, {"query", "needle"}}, qctx);
    CHECK(!ev_res.is_error);
    CHECK(ev_res.output.find("seq 1 | prompt") != std::string::npos &&
          ev_res.output.find("seq 3 | thinking") != std::string::npos &&
          ev_res.output.find("seq 4 | tool-call") != std::string::npos);
    auto context_res = event_tool->execute({{"session_id", "s1"}, {"query", "harness"}}, qctx);
    CHECK(!context_res.is_error && context_res.output.find("No prior event matches found.") != std::string::npos);
    auto title_res = event_tool->execute({{"session_id", "s1"}, {"query", "sqlite"}, {"fields", {"title"}}}, qctx);
    CHECK(!title_res.is_error && title_res.output.find("seq 0 | title") != std::string::npos &&
          title_res.output.find("Sqlite design review") != std::string::npos);
  }
}

// 8) sessionSearch 持久化索引（R-11）与深层长路径会话创建（R-28）。
void testSessionSearchPersistenceAndLongPaths() {
  using namespace dsh::compat;
  TempDir tmp;
  auto store = std::make_shared<SessionStore>(tmp.path / "sessions");
  const std::string ws = dsh::utf::wideToUtf8((tmp.path / "ws").wstring());
  auto mk = [](const char* type, uint64_t seq, int64_t time_ms, nlohmann::json data) {
    SessionEvent ev; ev.type = type; ev.seq = seq; ev.time_ms = time_ms; ev.data = std::move(data); ev.surface_op = true; return ev;
  };
  auto promptEv = [&](uint64_t seq, const std::string& text) {
    return mk("user/message", seq, 1000 + static_cast<int64_t>(seq),
              {{"source", {{"kind", "user"}}}, {"content", nlohmann::json::array({{{"type", "text"}, {"text", text}}})}});
  };
  auto addSession = [&](const std::string& id, const std::vector<SessionEvent>& evs, std::optional<std::string> parent = std::nullopt) {
    SessionHeader hdr; hdr.id = id; hdr.cwd = ws; hdr.created_at_ms = 1000; hdr.parent_session = std::move(parent);
    auto res = store->createSession(hdr, evs);
    CHECK(res.ok());
    if (res) res.value().close();
  };
  addSession("p1", {mk("session/title", 0, 900, {{"title", "Zephyr 会话搜索指南"}}), promptEv(1, "alpha zephyr 会话搜索 guide")});
  addSession("p2", {mk("session/title", 0, 901, {{"title", "Beta notes"}}), promptEv(1, "beta quasar content")});
  addSession("p3", {mk("session/title", 0, 902, {{"title", "Gamma notes"}}), promptEv(1, "gamma ordinary content")});

  SessionSearchServiceConfig mem_cfg;
  mem_cfg.persist_index = false;
  mem_cfg.preheat_on_start = false;
  SessionSearchService mem_service(store, mem_cfg);

  SessionSearchServiceConfig persist_cfg;
  persist_cfg.persist_index = true;
  persist_cfg.preheat_on_start = false;
  persist_cfg.build_sessions = 1;  // 每次切片 1 个：重启后首次即 complete 可证明命中了 SQLite 而非新算切片。
  SessionSearchQuery q; q.query = "zephyr";
  SessionSearchQuery app_q; app_q.query = "uniqueAppendedToken";

  {
    SessionSearchService svc(store, persist_cfg);
    const auto info = svc.storageInfo();
    CHECK(info.persist_enabled && info.has_fts5_trigram && info.sqlite_version >= 3034000);
    CHECK(info.db_path.parent_path() == tmp.path / "dsh-native" / "cache" / "session-search");

    SessionSearchResult res;
    SessionSearchOptions opt;
    bool cont = false;
    for (int guard = 0; guard < 20; ++guard) {
      opt.continuation = cont;
      auto r = svc.search(q, opt);
      CHECK(r.ok());
      if (!r) return;
      res = r.value();
      if (res.complete) break;
      CHECK(res.progress.has_value() && res.progress->state == SessionSearchProgress::State::Indexing);
      cont = true;
    }
    CHECK(res.complete);
    auto mem_ref = mem_service.search(q);
    SessionSearchOptions next;
    next.continuation = true;
    for (int i = 0; i < 3 && mem_ref && !mem_ref.value().complete; ++i) {
      mem_ref = mem_service.search(q, next);
    }
    CHECK(mem_ref.ok() && mem_ref.value().complete && res.items.size() == mem_ref.value().items.size());

    SessionSearchQuery cjk_q; cjk_q.query = "会话";
    auto cjk = svc.search(cjk_q);
    CHECK(cjk.ok() && cjk.value().items.size() == 1 && cjk.value().items[0].session_id == "p1");
    SessionSearchQuery short_q; short_q.query = "ze";
    auto short_res = svc.search(short_q);
    CHECK(short_res.ok() && short_res.value().items.size() == 1 && short_res.value().items[0].session_id == "p1");

    auto snap1 = store->statSession("p1");
    CHECK(snap1.ok() && snap1.value().has_value());
    if (snap1 && snap1.value().has_value()) {
      auto w = store->openForWrite((*snap1.value()).log_path);
      CHECK(w.ok());
      if (w) { CHECK(w.value().appendEvents({promptEv(2, "uniqueAppendedToken here")}).ok()); w.value().close(); }
    }
    auto app_res = svc.search(app_q);
    CHECK(app_res.ok() && app_res.value().items.size() == 1 && app_res.value().items[0].session_id == "p1");
    auto full1 = store->readSessionById(ws, "p1");
    CHECK(full1.ok());
    if (full1) {
      addSession("p1-fork", full1.value().events, "p1");
      auto fork_res = svc.search(app_q);
      CHECK(fork_res.ok() && fork_res.value().items.size() == 2);
    }
    auto resv = store->reserveDeletion("p2");
    CHECK(resv.ok());
    if (resv) CHECK(resv.value().deleteHistory().ok());
    SessionSearchQuery del_q; del_q.query = "quasar";
    auto del_res = svc.search(del_q);
    CHECK(del_res.ok() && del_res.value().items.empty());
    svc.close();
  }

  // 重启后：revision 与 SQLite 一致的全部会话直接命中持久化索引，首次非续片查询即 complete。
  auto store2 = std::make_shared<SessionStore>(tmp.path / "sessions");
  std::filesystem::path db_file;
  {
    SessionSearchService svc2(store2, persist_cfg);
    db_file = svc2.storageInfo().db_path;
    CHECK(std::filesystem::exists(db_file));
    auto warm = svc2.search(app_q);
    CHECK(warm.ok() && warm.value().complete && warm.value().items.size() == 2);
    auto warm_z = svc2.search(q);
    CHECK(warm_z.ok() && warm_z.value().complete && warm_z.value().items.size() == 2);  // p1 与 fork 子会话 p1-fork
    svc2.close();
  }

  // 损坏索引文件：打开时自动删除重建，搜索仍返回完整正确结果。
  {
    CHECK(!db_file.empty() && std::filesystem::exists(db_file));
    std::ofstream out(db_file, std::ios::binary | std::ios::trunc);
    const std::string junk(2048, 'X');
    out.write(junk.data(), static_cast<std::streamsize>(junk.size()));
    out.close();
    auto reopened = std::make_shared<SessionStore>(tmp.path / "sessions");
    SessionSearchService svc3(reopened, persist_cfg);
    CHECK(svc3.storageInfo().persist_enabled);
    SessionSearchOptions opt;
    SessionSearchResult res;
    bool cont = false;
    for (int guard = 0; guard < 20; ++guard) {
      opt.continuation = cont;
      auto r = svc3.search(app_q, opt);
      CHECK(r.ok());
      if (!r) break;
      res = r.value();
      if (res.complete) break;
      cont = true;
    }
    CHECK(res.complete && res.items.size() == 2);
    svc3.close();
  }

  // 后台预热：不主动续片驱动，预热线程落盘后非续片查询转 complete。
  {
    SessionSearchServiceConfig pre_cfg;
    pre_cfg.persist_index = true;
    pre_cfg.preheat_on_start = true;
    pre_cfg.preheat_batch = 8;
    auto reopened = std::make_shared<SessionStore>(tmp.path / "sessions");
    SessionSearchService svc4(reopened, pre_cfg);
    bool settled = false;
    for (int i = 0; i < 60 && !settled; ++i) {
      auto r = svc4.search(q);
      CHECK(r.ok());
      if (r && r.value().complete) settled = true;
      else std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    CHECK(settled);
    svc4.close();
  }

  // R-28：深层 TEMP（会话日志全路径 >260）下创建/追加/检索会话不报错。
  {
    std::filesystem::path deep = std::filesystem::temp_directory_path() / "dsh_r28_plugin_session";
    while (deep.wstring().size() < 195) deep /= std::filesystem::path(std::wstring(32, L'd'));
    std::error_code ec;
    std::filesystem::create_directories(dsh::compat::toNativeLongPath(deep), ec);
    CHECK(!ec);
    {
      SessionStore deep_store(deep / "sessions");
      SessionHeader hdr; hdr.id = "deep-temp-session"; hdr.cwd = ws; hdr.created_at_ms = 5000;
      auto created = deep_store.createSession(hdr, {promptEv(0, "deepPathSearchNeedle")});
      CHECK(created.ok());
      if (created) {
        CHECK(created.value().logPath().wstring().size() >= 260);
        created.value().close();
      }
      auto shared_deep = std::make_shared<SessionStore>(deep / "sessions");
      SessionSearchServiceConfig deep_cfg;
      deep_cfg.persist_index = false; deep_cfg.preheat_on_start = false;
      SessionSearchService deep_svc(shared_deep, deep_cfg);
      SessionSearchQuery dq; dq.query = "deepPathSearchNeedle";
      auto dr = deep_svc.search(dq);
      CHECK(dr.ok() && dr.value().items.size() == 1 && dr.value().items[0].session_id == "deep-temp-session");
      deep_svc.close();
    }
    std::filesystem::remove_all(dsh::compat::toNativeLongPath(std::filesystem::temp_directory_path() / "dsh_r28_plugin_session"), ec);
  }
}

// 设置导航宿主 API：按 section 转发到宿主设置入口，并沿设置入口的 host_ui 能力门鉴权。
class StubHostSettingsActions final : public dsh::plugin::ExternalPluginHostActions {
public:
  std::string opened_section;
  int opened_count = 0;

  dsh::Result<void> openSession(std::string_view) override { return dsh::Result<void>::success(); }
  dsh::Result<void> openFile(std::string_view, size_t) override { return dsh::Result<void>::success(); }
  dsh::Result<std::string> saveFileWithDialog(std::string_view, std::string_view, std::string_view) override {
    return std::string{};
  }
  void showToast(std::string_view, std::string_view, std::string_view, std::string_view, std::string_view,
                 const nlohmann::json&) override {}
  dsh::Result<void> openSettingsSection(std::string_view section) override {
    opened_section = std::string(section);
    ++opened_count;
    return dsh::Result<void>::success();
  }
};

void testHostSettingsOpenApiAndGate() {
  auto services = std::make_shared<dsh::plugin::ServiceRegistry>();
  auto stub = std::make_shared<StubHostSettingsActions>();
  services->put<dsh::plugin::ExternalPluginHostActions>(stub);

  dsh::plugin::HostApiDispatcher::Context ctx;
  ctx.plugin_id = "acme";
  ctx.services = services;

  // 没有 host_ui 能力：鉴权失败且不触达宿主设置入口。
  bool denied = false;
  try {
    (void)dsh::plugin::HostApiDispatcher::dispatchRequest(ctx, "dsh/host/settings/open",
                                                           nlohmann::json{{"section", "acme"}}, {});
  } catch (const dsh::proto::rpc::JsonRpcErrorException& ex) {
    denied = ex.code() == -32003;
  }
  CHECK(denied);
  CHECK(stub->opened_count == 0 && stub->opened_section.empty());

  // 有 host_ui：原样转发 section；缺省时转发空串由宿主导入默认分区。
  ctx.capabilities = {"host_ui"};
  auto res = dsh::plugin::HostApiDispatcher::dispatchRequest(ctx, "dsh/host/settings/open",
                                                              nlohmann::json{{"section", "acme"}}, {});
  CHECK(res.value("ok", false) == true);
  CHECK(stub->opened_count == 1 && stub->opened_section == "acme");

  auto res_default = dsh::plugin::HostApiDispatcher::dispatchRequest(ctx, "dsh/host/settings/open",
                                                                      nlohmann::json::object(), {});
  CHECK(res_default.value("ok", false) == true);
  CHECK(stub->opened_count == 2 && stub->opened_section.empty());
}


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
    std::cout << "[6/6] testSessionSearchTextAndServiceContract..." << std::endl;
    testSessionSearchTextAndServiceContract();
    std::cout << "[6b/6] testSessionSearchPersistenceAndLongPaths..." << std::endl;
    testSessionSearchPersistenceAndLongPaths();
    std::cout << "[7/7] testHostSettingsOpenApiAndGate..." << std::endl;
    testHostSettingsOpenApiAndGate();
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
