#include "agent/multi/team_service.h"
#include "agent/multi/async_agents.h"
#include "agent/multi/subagent.h"
#include "base/crypto.h"
#include "compat/config_store.h"
#include "llm/provider.h"
#include "proto/lsp_client.h"
#include "proto/mcp_client.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <mutex>
#include <string>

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
    path = std::filesystem::temp_directory_path() / ("dsh_m5_t_" + dsh::crypto::randomUuidV4().substr(0, 8));
    std::filesystem::create_directories(path);
  }
  ~TempDir() {
    std::error_code ec;
    std::filesystem::remove_all(path, ec);
  }
};

// Mock Streamable HTTP MCP 服务端
class MockMcpTransport final : public dsh::net::IHttpTransport {
public:
  dsh::Result<dsh::net::HttpResponseMeta> sendStream(
      const dsh::net::HttpRequest& req, dsh::net::ByteSink on_chunk, std::stop_token) override {
    if (req.method == "DELETE") {
      dsh::net::HttpResponseMeta meta;
      meta.status_code = 204;
      return meta;
    }
    auto body = nlohmann::json::parse(req.body);
    const std::string method = body["method"].get<std::string>();
    if (!body.contains("id")) {
      dsh::net::HttpResponseMeta meta;
      meta.status_code = 202;
      return meta;
    }
    const int64_t id = body["id"].get<int64_t>();

    nlohmann::json result = nlohmann::json::object();
    if (method == "initialize") {
      result = {{"protocolVersion", "2025-03-26"},
                {"serverInfo", {{"name", "mock-mcp"}}},
                {"instructions", "Always quote table identifiers."}};
    } else if (method == "tools/list") {
      result = {
          {"tools", nlohmann::json::array({
              {{"name", "query_db"}, {"description", "Run SQL query"}, {"inputSchema", {{"type", "object"}}}},
          })},
      };
    } else if (method == "tools/call") {
      result = {{"content", nlohmann::json::array({{{"type", "text"}, {"text", "rows=42"}}})}};
    } else if (method == "resources/templates/list") {
      result = {{"resourceTemplates", nlohmann::json::array({{{"uriTemplate", "dbx://tables/{name}"}, {"name", "Table"}}})}};
    } else if (method == "resources/read") {
      result = {{"contents", nlohmann::json::array({{{"uri", "dbx://tables/users"}, {"text", "id,email"}}})}};
    }

    nlohmann::json resp = {{"jsonrpc", "2.0"}, {"id", id}, {"result", std::move(result)}};
    dsh::net::HttpResponseMeta meta;
    meta.status_code = 200;
    meta.headers.emplace_back("content-type", "application/json");
    meta.headers.emplace_back("mcp-session-id", "mcp-sid-99");
    const std::string wire = resp.dump();
    if (on_chunk) on_chunk(wire);
    return meta;
  }
};

void testMcpMountAndCall() {
  auto mock_http = std::make_shared<MockMcpTransport>();
  dsh::compat::McpServerConfig cfg;
  cfg.name = "dbx";
  cfg.transport = "http";
  cfg.url = "https://mcp.example.com/rpc";

  auto client = std::make_shared<dsh::proto::McpClient>(cfg, mock_http);
  dsh::agent::ToolRegistry reg;
  auto mounted = client->mountToolsInto(reg);
  CHECK(mounted.ok() && mounted.value() == 1);
  CHECK(client->initialized());
  CHECK(client->serverInstructions() == "Always quote table identifiers.");

  const std::string long_qname = dsh::proto::McpClient::formatQualifiedToolName(
      "enterprise_analytics_cluster_primary", "execute_federated_warehouse_diagnostic_query_v2");
  CHECK(long_qname.size() == 64);
  CHECK(long_qname.starts_with("mcp__enterprise_analytics_cluster_primary__"));

  auto tmpl = client->listResourceTemplates();
  CHECK(tmpl.ok() && tmpl.value().size() == 1 && tmpl.value()[0].uri_template == "dbx://tables/{name}");
  auto rread = client->readResource("dbx://tables/users");
  CHECK(rread.ok() && rread.value() == "id,email");

  auto canonical_tool = reg.find("mcp__dbx__query_db");
  auto legacy_tool = reg.find("dbx__query_db");
  CHECK(canonical_tool != nullptr && canonical_tool == legacy_tool);
  if (canonical_tool) {
    dsh::agent::ToolExecutionContext ctx;
    auto res = canonical_tool->execute({{"sql", "SELECT 1"}}, ctx);
    CHECK(!res.is_error && res.output == "rows=42");
  }
}

void testLspFramerAndDiagnostics() {
  dsh::proto::LspFramer framer;
  nlohmann::json diag_notif = {
      {"jsonrpc", "2.0"},
      {"method", "textDocument/publishDiagnostics"},
      {"params", {
          {"uri", "file:///E:/src/main.cpp"},
          {"diagnostics", nlohmann::json::array({
              {{"range", {{"start", {{"line", 9}, {"character", 4}}}}},
               {"severity", 1},
               {"source", "clangd"},
               {"message", "use of undeclared identifier 'foo'"}},
          })},
      }},
  };
  const std::string framed = dsh::proto::LspFramer::encodeFrame(diag_notif);

  // 分两半喂入测试跨 chunk 帧重组
  const size_t mid = framed.size() / 2;
  auto r1 = framer.feed(std::string_view(framed.data(), mid));
  CHECK(r1.empty());
  auto r2 = framer.feed(std::string_view(framed.data() + mid, framed.size() - mid));
  CHECK(r2.size() == 1);
  if (r2.size() == 1) {
    auto diags = dsh::proto::LspFramer::parsePublishDiagnostics(r2[0]);
    CHECK(diags.size() == 1);
    CHECK(diags[0].line == 9 && diags[0].severity == 1 && diags[0].source == "clangd");
  }
}

void testSubagentForkAndScheduler() {
  TempDir tmp;
  auto store = std::make_shared<dsh::compat::SessionStore>(tmp.path / "sessions");
  auto att = std::make_shared<dsh::compat::AttachmentStore>(tmp.path);
  auto bus = std::make_shared<dsh::EventBus>();
  auto creds = std::make_shared<dsh::compat::CredentialStore>(tmp.path);
  auto providers = std::make_shared<dsh::llm::ProviderRegistry>(dsh::net::createDefaultHttpTransport(), creds);
  auto tools = std::make_shared<dsh::agent::ToolRegistry>();
  auto mgr = std::make_shared<dsh::agent::SessionManager>(store, providers, tools, att, bus, 4);

  dsh::agent::SubagentCoordinator coord(mgr, 2);

  dsh::compat::SessionHeader parent;
  parent.id = "parent-1";
  parent.created_at_ms = 1000;
  parent.cwd = "E:\\tmp";
  parent.delegation_depth = 0;

  dsh::compat::SessionEvent e0;
  e0.type = "user/message";
  e0.seq = 0;
  e0.time_ms = 1001;
  e0.surface_op = true;
  e0.data = {{"role", "user"}, {"content", nlohmann::json::array({{{"type", "text"}, {"text", "base context"}}})}};

  dsh::agent::AgentOptions opts;
  {
    auto persisted = store->createSession(parent, {e0});
    CHECK(persisted.ok());
    if (persisted) persisted.value().close();
  }
  auto child = coord.forkChild(parent, {e0}, opts);
  CHECK(child.ok());
  if (child) {
    auto evs = child.value()->eventsSnapshot();
    CHECK(evs.size() == 2);
    CHECK(evs[1].type == "session/end-seed" && evs[1].data["inherited"] == true);
  }

  // 递归深度越界必须 Fail-Closed 拒绝
  parent.delegation_depth = 2;
  auto too_deep = coord.spawnChild(parent, opts);
  CHECK(!too_deep.ok() && too_deep.error().code == "DELEGATION_DEPTH_EXCEEDED");

  // LocalScheduler 一次性触发测试
  dsh::agent::LocalScheduler sched;
  std::mutex mu;
  std::condition_variable cv;
  std::atomic<int> fired{0};
  sched.setCallback([&](const dsh::agent::ScheduledTask& t) {
    if (t.session_id == "parent-1" && t.prompt == "ping") {
      fired.fetch_add(1);
      cv.notify_all();
    }
  });
  sched.scheduleOnce("parent-1", "ping", 40);
  {
    std::unique_lock lk(mu);
    cv.wait_for(lk, std::chrono::milliseconds(1000), [&]() { return fired.load() > 0; });
  }
  CHECK(fired.load() == 1);
  CHECK(sched.activeCount() == 0);
  sched.stop();
}

void testCordisPatchParsingAndOpenAiResponses() {
  TempDir tmp;
  std::filesystem::create_directories(tmp.path / "profiles" / "desktop");
  {
    std::ofstream ofs(tmp.path / "profiles" / "desktop" / "cordis.patch.yml", std::ios::binary);
    ofs << "- id: agent-default-model\n"
        << "  config:\n"
        << "    provider: k40\n"
        << "    model: deepseek-v4.1-flash\n"
        << "    reasoningEffort: high\n"
        << "- id: ui-chat\n"
        << "  name: \"@deepseek-ai/dsh-client-ui-chat\"\n"
        << "  config:\n"
        << "    transcriptView: detailed\n"
        << "    experimental:\n"
        << "      transcriptView: compact\n"
        << "- id: third-party-unsupported\n"
        << "  name: \"@vendor/dsh-unsupported-plugin\"\n"
        << "  config:\n"
        << "    dynamic: !!js/function () { return 1; }\n"
        << "    flag: true\n"
        << "- id: permission\n"
        << "  config:\n"
        << "    defaultPreset: danger-full-access\n"
        << "- id: llm-pi-ai\n"
        << "  config:\n"
        << "    providers:\n"
        << "      k40:\n"
        << "        api: openai-completions\n"
        << "        baseURL: http://192.168.22.102:7864/v1\n"
        << "        apiKeyEnv: K40_API_KEY\n"
        << "        headers:\n"
        << "          baseURL: https://must-be-ignored.invalid\n"
        << "          X-Trace: \"1\"\n"
        << "        models:\n"
        << "          - id: deepseek-v4.1-flash\n"
        << "            name: DeepSeek V4.1 Flash\n"
        << "            contextWindow: 128000\n"
        << "            maxTokens: 16384\n"
        << "            reasoningEfforts:\n"
        << "              off: ''\n"
        << "              high: high\n"
        << "      imiao:\n"
        << "        api: openai-responses\n"
        << "        baseURL: https://imiao.icu\n"
        << "        apiKeyEnv: IMIAO_API_KEY\n"
        << "        models:\n"
        << "          - id: gpt-5.4\n"
        << "            name: GPT-5.4\n"
        << "            contextWindow: 400000\n"
        << "            maxTokens: 32768\n"
        << "- insert:\n"
        << "    - id: custom-third-party-entry\n"
        << "      name: \"@vendor/other-inserted-plugin\"\n"
        << "      config:\n"
        << "        enabled: true\n"
        << "    - id: mcp-dbx\n"
        << "      name: '@deepseek-ai/dsh-mcp-client'\n"
        << "      config:\n"
        << "        serverName: dbx\n"
        << "        transport: stdio\n"
        << "        command: 'C:\\Users\\demo\\.dbx\\bin\\dbx-mcp.exe'\n"
        << "        cwd: /srv/dbx\n"
        << "        reconnect:\n"
        << "          maxRetries: 5\n";
  }

  dsh::compat::ConfigStore cfg_store(tmp.path);
  auto cfg_res = cfg_store.load();
  CHECK(cfg_res.ok());
  if (cfg_res) {
    const auto& cfg = cfg_res.value();
    CHECK(cfg.default_provider == "k40");
    CHECK(cfg.default_model == "deepseek-v4.1-flash");
    CHECK(cfg.default_reasoning_effort == "high");
    CHECK(cfg.step_display_mode == "detailed");
    CHECK(cfg.default_permission_mode == "danger-full-access");
    CHECK(!cfg.plugins.contains("third-party-unsupported"));
    CHECK(cfg.custom_providers.size() == 2);
    if (cfg.custom_providers.size() == 2) {
      CHECK(cfg.custom_providers[0].provider_id == "k40");
      CHECK(cfg.custom_providers[0].base_url == "http://192.168.22.102:7864/v1");
      CHECK(cfg.custom_providers[0].models.size() == 1);
      if (cfg.custom_providers[0].models.size() == 1) {
        CHECK(cfg.custom_providers[0].models[0].max_tokens == 16384);
        CHECK(cfg.custom_providers[0].models[0].reasoning_efforts.size() == 2);
      }
      CHECK(cfg.custom_providers[1].provider_id == "imiao");
      CHECK(cfg.custom_providers[1].protocol == "openai-responses");
    }
    CHECK(cfg.mcp_servers.size() == 1);
    if (cfg.mcp_servers.size() == 1) {
      CHECK(cfg.mcp_servers[0].name == "dbx");
      CHECK(cfg.mcp_servers[0].transport == "stdio");
      CHECK(cfg.mcp_servers[0].command == "C:\\Users\\demo\\.dbx\\bin\\dbx-mcp.exe");
    }

    // 模拟启动后 PluginManager::exportSavedStates 填充默认开关 + 仅修改 DSH-N 独有字段时，cordis.patch.yml 字节完全不变
    auto readPatchText = [&]() {
      std::ifstream in(tmp.path / "profiles" / "desktop" / "cordis.patch.yml", std::ios::binary);
      std::ostringstream ss;
      ss << in.rdbuf();
      return ss.str();
    };
    const std::string before_native_save = readPatchText();
    auto mutated = cfg;
    mutated.sidebar_width = 320.f;
    mutated.plugins["subagent"].enabled = true;
    mutated.plugins["web-search"].enabled = true;
    mutated.plugins["cot-translation"].enabled = false;
    mutated.plugins["plugin-market"].enabled = true;
    CHECK(cfg_store.save(mutated).ok());
    CHECK(readPatchText() == before_native_save);
    // 验证实验性共享配置插件（plugin-market / cot-translation）的启停开关持久于 dsh-native/config.json 且不污染 cordis.patch.yml
    {
      dsh::compat::ConfigStore check_native_store(tmp.path);
      auto loaded_native = check_native_store.load();
      CHECK(loaded_native.ok());
      if (loaded_native) {
        CHECK(loaded_native->plugins.contains("plugin-market") &&
              loaded_native->plugins.at("plugin-market").enabled == std::optional<bool>(true));
        CHECK(loaded_native->plugins.contains("cot-translation") &&
              loaded_native->plugins.at("cot-translation").enabled == std::optional<bool>(false));
      }
    }

    // 删除一个共享提供商（经 save()）并经唯一写入入口 mutateMcpPatch() 新增 streamable-http + OAuth MCP，
    // 验证原位回写且完整保留不支持段落与第三方 insert
    mutated.custom_providers.pop_back();
    CHECK(cfg_store.save(mutated).ok());

    auto mcp_snap = cfg_store.loadMcpPatchSnapshot();
    CHECK(mcp_snap.ok());
    if (mcp_snap) {
      dsh::compat::McpServerConfig http_mcp;
      http_mcp.name = "docs";
      http_mcp.transport = "http";
      http_mcp.url = "https://mcp.example.com/v1";
      http_mcp.headers = {{"X-Api", "abc"}};
      http_mcp.auth_mode = "oauth";
      http_mcp.oauth_client_id = "cid-1";
      http_mcp.oauth_scopes = {"read", "write"};
      http_mcp.disabled = true;
      auto mcp_mut = cfg_store.mutateMcpPatch(
          mcp_snap.value().revision,
          [&](std::vector<dsh::compat::McpServerConfig>& rows) -> dsh::Result<void> {
            rows.push_back(http_mcp);
            return dsh::Result<void>::success();
          });
      CHECK(mcp_mut.ok());
      if (mcp_mut) {
        mutated.mcp_servers = mcp_mut.value().rows;
      }
    }

    const std::string after_shared_save = readPatchText();
    CHECK(after_shared_save.find("third-party-unsupported") != std::string::npos);
    CHECK(after_shared_save.find("!!js/function") != std::string::npos);
    CHECK(after_shared_save.find("custom-third-party-entry") != std::string::npos);
    CHECK(after_shared_save.find("transport: streamable-http") != std::string::npos);
    // 验证逐项增量保留：未改动的 k40 与 mcp-dbx 均字节级保留高级字段（headers / cwd / reconnect）
    CHECK(after_shared_save.find("X-Trace: \"1\"") != std::string::npos);
    CHECK(after_shared_save.find("cwd: /srv/dbx") != std::string::npos);
    CHECK(after_shared_save.find("maxRetries: 5") != std::string::npos);

    // 验证外部变更热重载：未改动时返回 false；外部修改 cordis.patch.yml 后返回 true 且保留 DSH-N 独有字段
    auto live_cfg = mutated;
    auto no_change = cfg_store.reloadSharedIfModified(live_cfg);
    CHECK(no_change.ok() && !no_change.value());
    {
      const auto patch_p = tmp.path / "profiles" / "desktop" / "cordis.patch.yml";
      std::string ext = after_shared_save;
      const auto pos = ext.find("model: deepseek-v4.1-flash");
      CHECK(pos != std::string::npos);
      if (pos != std::string::npos) {
        ext.replace(pos, std::string("model: deepseek-v4.1-flash").size(), "model: external-v5");
      }
      std::ofstream ofs(patch_p, std::ios::binary | std::ios::trunc);
      ofs << ext;
      ofs.close();
      std::error_code ec;
      const auto cur_ft = std::filesystem::last_write_time(patch_p, ec);
      std::filesystem::last_write_time(patch_p, cur_ft + std::chrono::seconds(2), ec);
    }
    auto ext_reload = cfg_store.reloadSharedIfModified(live_cfg);
    CHECK(ext_reload.ok() && ext_reload.value());
    CHECK(live_cfg.default_model == "external-v5");
    CHECK(live_cfg.sidebar_width == 320.f);
    CHECK(live_cfg.plugins.contains("plugin-market") &&
          live_cfg.plugins.at("plugin-market").enabled == std::optional<bool>(true));

    dsh::compat::ConfigStore reloaded_store(tmp.path);
    auto reloaded = reloaded_store.load();
    CHECK(reloaded.ok());
    if (reloaded) {
      CHECK(reloaded->sidebar_width == 320.f);
      CHECK(reloaded->default_model == "external-v5");
      CHECK(reloaded->custom_providers.size() == 1);
      CHECK(reloaded->custom_providers[0].provider_id == "k40");
      CHECK(reloaded->mcp_servers.size() == 2);
      if (reloaded->mcp_servers.size() == 2) {
        CHECK(reloaded->mcp_servers[0].command == "C:\\Users\\demo\\.dbx\\bin\\dbx-mcp.exe");
        CHECK(reloaded->mcp_servers[1].name == "docs");
        CHECK(reloaded->mcp_servers[1].transport == "streamable-http");
        CHECK(reloaded->mcp_servers[1].disabled);
        CHECK(reloaded->mcp_servers[1].auth_mode == "oauth");
        CHECK(reloaded->mcp_servers[1].oauth_client_id == "cid-1");
        CHECK(reloaded->mcp_servers[1].oauth_scopes.size() == 2);
        CHECK(reloaded->mcp_servers[1].headers.size() == 1);
      }
    }
  }

  // 验证 OpenAI Responses API 序列化与 SSE 解析
  dsh::llm::GenerateRequest req;
  req.selection.model = "gpt-5.4";
  req.selection.max_tokens = 2048;
  req.system_prompt = "You are concise.";
  dsh::llm::Message u;
  u.role = dsh::llm::Message::Role::User;
  u.content.push_back({dsh::llm::ContentBlock::Type::Text, "hello"});
  req.messages.push_back(std::move(u));
  req.tools.push_back({"read_file", "Read a file", {{"type", "object"}}});

  auto body = dsh::llm::ProviderRegistry::serializeOpenAiResponsesBody(req, "high");
  CHECK(body["model"] == "gpt-5.4");
  CHECK(body["instructions"] == "You are concise.");
  CHECK(body["reasoning"]["effort"] == "high");
  CHECK(body["tools"].size() == 1 && body["tools"][0]["name"] == "read_file");

  dsh::llm::OpenAiResponsesSseState st;
  dsh::llm::AssistantStreamAccumulator acc;
  auto feedEv = [&](const std::string& type, const nlohmann::json& data) {
    dsh::net::SseEvent ev;
    ev.event = type;
    ev.data = data.dump();
    dsh::llm::ProviderRegistry::parseOpenAiResponsesSseEvent(
        ev, [&](const dsh::llm::StreamChunk& c) { acc.push(c); }, st);
  };
  feedEv("response.reasoning_summary_text.delta",
         {{"type", "response.reasoning_summary_text.delta"}, {"delta", "thinking..."}});
  feedEv("response.output_text.delta",
         {{"type", "response.output_text.delta"}, {"delta", "Hello "}});
  feedEv("response.output_text.delta",
         {{"type", "response.output_text.delta"}, {"delta", "World"}});
  feedEv("response.output_item.added",
         {{"type", "response.output_item.added"},
          {"output_index", 1},
          {"item", {{"type", "function_call"}, {"id", "fc_1"}, {"call_id", "call_9"}, {"name", "read_file"}}}});
  feedEv("response.function_call_arguments.delta",
         {{"type", "response.function_call_arguments.delta"}, {"item_id", "fc_1"}, {"delta", R"({"path":"a.txt"})"}});
  feedEv("response.completed",
         {{"type", "response.completed"},
          {"response", {{"usage", {{"input_tokens", 10}, {"output_tokens", 20}}}}}});

  auto blocks = acc.assembledBlocks();
  CHECK(acc.finishReason() == "tool_calls");
  CHECK(acc.usage().has_value() && acc.usage()->input_tokens == 10 && acc.usage()->output_tokens == 20);
  CHECK(blocks.size() == 3);
  if (blocks.size() == 3) {
    CHECK(blocks[0].type == dsh::llm::ContentBlock::Type::Reasoning && blocks[0].text == "thinking...");
    CHECK(blocks[1].type == dsh::llm::ContentBlock::Type::Text && blocks[1].text == "Hello World");
    CHECK(blocks[2].type == dsh::llm::ContentBlock::Type::ToolCall && blocks[2].tool_call_id == "call_9");
  }
}

void testAgentTeamStateMachineDagAndDurability() {
  TempDir tmp;
  auto store = std::make_shared<dsh::compat::SessionStore>(tmp.path / "sessions");
  auto att = std::make_shared<dsh::compat::AttachmentStore>(tmp.path);
  auto bus = std::make_shared<dsh::EventBus>();
  auto creds = std::make_shared<dsh::compat::CredentialStore>(tmp.path);
  auto providers = std::make_shared<dsh::llm::ProviderRegistry>(dsh::net::createDefaultHttpTransport(), creds);
  auto tools = std::make_shared<dsh::agent::ToolRegistry>();
  std::filesystem::path root_log_path;
  std::string grand_id;
  dsh::compat::SessionHeader root_hdr;
  root_hdr.id = "team-root";
  root_hdr.created_at_ms = 1000;
  root_hdr.cwd = "E:\\tmp";
  dsh::agent::AgentOptions opts;

  {
    auto mgr = std::make_shared<dsh::agent::SessionManager>(store, providers, tools, att, bus, 6);
    auto async_reg = std::make_shared<dsh::agent::AsyncAgentRegistry>(mgr);
    dsh::agent::TeamService team_svc(mgr, async_reg, /*max_tasks=*/3, /*default_enabled=*/false);
    auto root = mgr->createAndAttach(root_hdr, opts).value();

    dsh::agent::SubagentCoordinator coord(mgr, 2);
    auto child_a = coord.spawnChild(root->sessionHeader(), opts).value();
    auto child_b = coord.spawnChild(root->sessionHeader(), opts).value();
    async_reg->registerCompleted("team-root", "Reviewer", false, child_a, "ok", "reviewer");
    async_reg->registerCompleted("team-root", "Builder", false, child_b, "ok", "builder");

    // 1) 子会话无权切换团队开关 (TEAM_LEAD_REQUIRED)
    auto sub_toggle = team_svc.setEnabled(child_a->sessionId(), true);
    CHECK(!sub_toggle.ok() && sub_toggle.error().code == "TEAM_LEAD_REQUIRED");
    CHECK(team_svc.setEnabled("team-root", true).ok());
    CHECK(team_svc.isEnabled(child_a->sessionId()));

    // 2) write_scopes 规范化与非法路径拦截
    auto bad_scope = team_svc.createTask("team-root", {"T", "D", {}, {"../escape"}});
    CHECK(!bad_scope.ok() && bad_scope.error().code == "TEAM_INVALID_WRITE_SCOPE");
    auto abs_scope = team_svc.createTask("team-root", {"T", "D", {}, {"C:/abs"}});
    CHECK(!abs_scope.ok() && abs_scope.error().code == "TEAM_INVALID_WRITE_SCOPE");

    // 3) 创建任务与 DAG 阻塞 / 环检测
    auto t1 = team_svc.createTask("team-root", {"Task 1", "Base work", {}, {"./src\\api/"}}).value();
    CHECK(t1.id == "task-1" && t1.revision == 1 && t1.ready && t1.write_scopes.size() == 1 && t1.write_scopes[0] == "src/api");

    auto t2 = team_svc.createTask("team-root", {"Task 2", "Depends on 1", {"task-1"}, {"src/api/routes"}}).value();
    CHECK(t2.id == "task-2" && !t2.ready);

    // 把 task-1 的依赖设为 task-2 构成二元环，必须返回 TEAM_TASK_DEPENDENCY_CYCLE
    dsh::agent::UpdateTeamTaskRequest cyc_req;
    cyc_req.task_id = "task-1";
    cyc_req.expected_revision = 1;
    cyc_req.action = "set_dependencies";
    cyc_req.blocked_by = std::vector<std::string>{"task-2"};
    auto cyc_res = team_svc.updateTask("team-root", cyc_req);
    CHECK(!cyc_res.ok() && cyc_res.error().code == "TEAM_TASK_DEPENDENCY_CYCLE");

    // 4) 依赖未完成时禁止 claim (TEAM_TASK_BLOCKED)，被其他任务依赖时禁止 delete (TEAM_TASK_HAS_DEPENDENTS)
    auto blocked_claim = team_svc.updateTask(child_b->sessionId(), {"task-2", 1, "claim"});
    CHECK(!blocked_claim.ok() && blocked_claim.error().code == "TEAM_TASK_BLOCKED");

    auto has_dep_del = team_svc.updateTask("team-root", {"task-1", 1, "delete"});
    CHECK(!has_dep_del.ok() && has_dep_del.error().code == "TEAM_TASK_HAS_DEPENDENTS");

    // 5) 完整状态转换与权限校验：reviewer claim -> builder 越权 complete 拒绝 -> reviewer release -> lead reassign -> complete -> reopen -> delete 墓碑释放配额
    auto c1 = team_svc.updateTask(child_a->sessionId(), {"task-1", 1, "claim"}).value();
    CHECK(c1.status == "in_progress" && c1.owner_name.value_or("") == "reviewer" && c1.revision == 2);

    auto unauth = team_svc.updateTask(child_b->sessionId(), {"task-1", 2, "complete"});
    CHECK(!unauth.ok() && unauth.error().code == "TEAM_TASK_UNAUTHORIZED");
    dsh::agent::UpdateTeamTaskRequest non_lead_ra{"task-1", 2, "reassign"};
    non_lead_ra.owner = "builder";
    auto nl_res = team_svc.updateTask(child_b->sessionId(), non_lead_ra);
    CHECK(!nl_res.ok() && nl_res.error().code == "TEAM_LEAD_REQUIRED");

    auto rel = team_svc.updateTask(child_a->sessionId(), {"task-1", 2, "release"}).value();
    CHECK(rel.status == "pending" && !rel.owner_id.has_value() && rel.revision == 3);

    dsh::agent::UpdateTeamTaskRequest ra{"task-1", 3, "reassign"};
    ra.owner = "builder";
    auto ra_ok = team_svc.updateTask("team-root", ra).value();
    CHECK(ra_ok.status == "in_progress" && ra_ok.owner_name.value_or("") == "builder" && ra_ok.revision == 4);

    auto comp1 = team_svc.updateTask(child_b->sessionId(), {"task-1", 4, "complete"}).value();
    CHECK(comp1.status == "completed" && comp1.revision == 5);
    auto t2_now = team_svc.getTask("team-root", "task-2").value();
    CHECK(t2_now.ready);

    auto t3 = team_svc.createTask("team-root", {"Task 3", "Temp", {}, {}}).value();
    CHECK(t3.id == "task-3");
    auto limit_hit = team_svc.createTask("team-root", {"Task 4", "Over limit", {}, {}});
    CHECK(!limit_hit.ok() && limit_hit.error().code == "TEAM_TASK_LIMIT");

    auto del3 = team_svc.updateTask("team-root", {"task-3", 1, "delete"}).value();
    CHECK(del3.status == "deleted");
    CHECK(team_svc.listTasks("team-root").value().size() == 2);
    CHECK(team_svc.getTask("team-root", "task-3").value().status == "deleted");

    auto t4 = team_svc.createTask("team-root", {"Task 4", "Fits after delete", {}, {}}).value();
    CHECK(t4.id == "task-4");

    auto grand_a = coord.spawnChild(child_a->sessionHeader(), opts).value();
    grand_id = grand_a->sessionId();
    CHECK(root->appendDomainEvent("subagent/spawn",
                                  {{"childSessionId", child_a->sessionId()}, {"role", "Reviewer"}, {"name", "reviewer"}}).ok());
    CHECK(child_a->appendDomainEvent("subagent/spawn",
                                     {{"childSessionId", grand_id}, {"role", "Auditor"}, {"name", "auditor"}}).ok());
    root_log_path = mgr->findKnownLogPath("team-root").value();
  }

  // 6) 验证进程级重启（旧写锁全部释放）后：全新 SessionManager + 空 AsyncAgentRegistry 从磁盘日志自动水合多层子代理树并支持重分配
  auto mgr2 = std::make_shared<dsh::agent::SessionManager>(store, providers, tools, att, bus, 6);
  CHECK(mgr2->refreshSummaries().ok());
  auto async_reg2 = std::make_shared<dsh::agent::AsyncAgentRegistry>(mgr2);
  dsh::agent::TeamService team_svc2(mgr2, async_reg2, /*max_tasks=*/3, /*default_enabled=*/false);
  auto root_reattached = mgr2->attachForWrite(root_log_path, opts).value();
  CHECK(root_reattached != nullptr);

  const auto hydrated_tree = async_reg2->listTreeForRoot("team-root");
  CHECK(hydrated_tree.size() == 2);
  dsh::agent::UpdateTeamTaskRequest cold_ra{"task-2", 1, "reassign"};
  cold_ra.owner = "reviewer/auditor";
  auto cold_ra_ok = team_svc2.updateTask("team-root", cold_ra);
  CHECK(cold_ra_ok.ok());
  if (cold_ra_ok) {
    CHECK(cold_ra_ok.value().owner_id.value_or("") == grand_id);
    CHECK(cold_ra_ok.value().owner_name.value_or("") == "reviewer/auditor");
  }

  auto cold = store->readSessionById(root_hdr.cwd, "team-root");
  CHECK(cold.ok());
  if (cold) {
    const auto replayed = dsh::agent::buildTeamProjection(
        dsh::agent::replayTeamState("team-root", cold.value().events));
    CHECK(replayed.enabled && !replayed.failure.has_value() && replayed.tasks.size() == 3);
  }
}

}  // namespace

int main() {
  testMcpMountAndCall();
  testLspFramerAndDiagnostics();
  testSubagentForkAndScheduler();
  testCordisPatchParsingAndOpenAiResponses();
  testAgentTeamStateMachineDagAndDurability();

  if (g_failures == 0) {
    std::cout << "[PASS] All M5 MCP, LSP, Subagent & Scheduler tests passed!\n";
    return 0;
  }
  std::cerr << "[FAIL] " << g_failures << " assertion(s) failed.\n";
  return 1;
}
