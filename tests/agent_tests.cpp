#include "agent/agent_loop.h"
#include "agent/context_gov.h"
#include "agent/session_manager.h"
#include "agent/session_repair.h"
#include "agent/surface.h"
#include "agent/system_prompt.h"
#include "agent/token_meter.h"
#include "base/crypto.h"
#include "base/utf.h"

#include <atomic>
#include <filesystem>
#include <iostream>
#include <string>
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
    path = std::filesystem::temp_directory_path() / ("dsh_agent_t_" + dsh::crypto::randomUuidV4().substr(0, 8));
    std::filesystem::create_directories(path);
  }
  ~TempDir() {
    std::error_code ec;
    std::filesystem::remove_all(path, ec);
  }
};

// 脚本化 Mock LLM Provider（驱动完整多步工具调用、Plan 拒绝、取消前缀与压缩）
class MockProvider final : public dsh::llm::ILlmProvider {
public:
  using StepFn = std::function<dsh::Result<void>(const dsh::llm::GenerateRequest&,
                                                 const dsh::llm::ChunkCallback&,
                                                 std::stop_token)>;
  std::vector<StepFn> steps;
  size_t call_count = 0;

  dsh::llm::ProviderInfo info() const override {
    dsh::compat::ModelDefinition m;
    m.id = "mock-1";
    m.name = "Mock 1";
    return {"mock", "Mock Provider", "mock", {m}, 128000};
  }

  dsh::Result<void> generateStream(const dsh::llm::GenerateRequest& req,
                                   const dsh::llm::ChunkCallback& on_chunk,
                                   std::stop_token stop) override {
    const size_t idx = call_count++;
    if (idx < steps.size()) {
      return steps[idx](req, on_chunk, stop);
    }
    return dsh::Result<void>::success();
  }
};

class EchoTool final : public dsh::agent::ITool {
public:
  bool mutating = false;
  std::string name_ = "echo";
  int calls = 0;

  EchoTool(std::string name, bool is_mutating) : mutating(is_mutating), name_(std::move(name)) {}

  dsh::llm::ToolSchema schema() const override {
    return {name_, "Echo input text", {{"type", "object"}}};
  }
  bool isMutating() const noexcept override { return mutating; }
  dsh::agent::ToolResult execute(const nlohmann::json& args, const dsh::agent::ToolExecutionContext&) override {
    ++calls;
    return {"echoed:" + args.value("msg", std::string{}), false, nlohmann::json{{"tag", "ok"}}};
  }
};

void testMultiStepToolLoopAndPlanMode() {
  TempDir tmp;
  auto store = std::make_shared<dsh::compat::SessionStore>(tmp.path / "sessions");
  auto att = std::make_shared<dsh::compat::AttachmentStore>(tmp.path);
  auto bus = std::make_shared<dsh::EventBus>();
  auto creds = std::make_shared<dsh::compat::CredentialStore>(tmp.path);
  auto registry = std::make_shared<dsh::llm::ProviderRegistry>(dsh::net::createDefaultHttpTransport(), creds);
  auto mock = std::make_shared<MockProvider>();

  // Step 1: 模型思考 + 调用 echo 工具；Step 2: 读取工具结果后给出最终回答
  mock->steps.push_back([](const dsh::llm::GenerateRequest& req, const dsh::llm::ChunkCallback& cb, std::stop_token) {
    CHECK(!req.tools.empty());
    cb({dsh::llm::StreamChunk::Kind::ReasoningDelta, 100, 0, "Need to call echo", "", "", std::nullopt, ""});
    cb({dsh::llm::StreamChunk::Kind::ToolCallStart, 110, 1, "", "call_1", "echo", std::nullopt, ""});
    cb({dsh::llm::StreamChunk::Kind::ToolCallDelta, 120, 1, R"({"msg":"hi"})", "call_1", "echo", std::nullopt, ""});
    cb({dsh::llm::StreamChunk::Kind::FinishReason, 130, 0, "", "", "", std::nullopt, "tool_calls"});
    return dsh::Result<void>::success();
  });
  mock->steps.push_back([](const dsh::llm::GenerateRequest& req, const dsh::llm::ChunkCallback& cb, std::stop_token) {
    // 确认模型看到了工具结果
    bool saw_tool_res = false;
    for (const auto& m : req.messages) {
      if (m.role == dsh::llm::Message::Role::Tool && !m.content.empty() &&
          m.content[0].text == "echoed:hi") {
        saw_tool_res = true;
      }
    }
    CHECK(saw_tool_res);
    cb({dsh::llm::StreamChunk::Kind::TextDelta, 200, 0, "All done!", "", "", std::nullopt, ""});
    cb({dsh::llm::StreamChunk::Kind::FinishReason, 210, 0, "", "", "", std::nullopt, "stop"});
    return dsh::Result<void>::success();
  });
  // Turn 2 (Plan Mode): 尝试调用 mutating write_tool -> 工具目录仍在但执行必须被 Plan Mode 拦截！
  mock->steps.push_back([](const dsh::llm::GenerateRequest& req, const dsh::llm::ChunkCallback& cb, std::stop_token) {
    CHECK(req.tools.size() == 2);  // KV Cache 稳定：写工具仍在目录中
    cb({dsh::llm::StreamChunk::Kind::ToolCallStart, 300, 0, "", "call_mut", "write_tool", std::nullopt, ""});
    cb({dsh::llm::StreamChunk::Kind::ToolCallDelta, 310, 0, R"({"msg":"bad"})", "call_mut", "write_tool", std::nullopt, ""});
    return dsh::Result<void>::success();
  });
  mock->steps.push_back([](const dsh::llm::GenerateRequest& req, const dsh::llm::ChunkCallback& cb, std::stop_token) {
    CHECK(!req.messages.empty() && req.messages.back().role == dsh::llm::Message::Role::Tool &&
          req.messages.back().is_error);
    cb({dsh::llm::StreamChunk::Kind::TextDelta, 350, 0, "Blocked as expected.", "", "", std::nullopt, ""});
    return dsh::Result<void>::success();
  });
  registry->registerProvider(mock);

  auto tools = std::make_shared<dsh::agent::ToolRegistry>();
  auto echo = std::make_shared<EchoTool>("echo", false);
  auto writer = std::make_shared<EchoTool>("write_tool", true);
  tools->registerTool(echo);
  tools->registerTool(writer);

  dsh::compat::SessionHeader hdr;
  hdr.id = "agent-test-1";
  hdr.created_at_ms = 1000;
  hdr.cwd = "E:\\tmp";
  auto handle = store->createSession(hdr);
  CHECK(handle.ok());

  dsh::agent::AgentOptions opts;
  opts.selection = {"mock", "mock-1", "high", 4096, std::nullopt};
  dsh::agent::AgentLoop loop(std::move(handle.value()), {}, registry, tools, att, bus, opts);

  std::string streamed_text;
  loop.setListener([&](const dsh::agent::StreamUpdate& u) {
    if (u.kind == dsh::agent::StreamUpdate::Kind::TextDelta) streamed_text += u.text;
  });

  loop.enqueueMessage("Please run echo");
  CHECK(loop.runPendingTurns().ok());
  CHECK(echo->calls == 1);
  CHECK(streamed_text == "All done!");

  // 切入 Plan Mode，验证写工具调用被严格拦截
  loop.setPlanMode(true);
  loop.enqueueMessage("Try mutating");
  CHECK(loop.runPendingTurns().ok());
  CHECK(writer->calls == 0);

  // 验证日志落盘可无损冷读并重建完整 Surface 与 Compact
  auto evs = loop.eventsSnapshot();
  CHECK(dsh::agent::extractSessionTitle(evs) == "Please run echo");
  const size_t before_msgs = dsh::agent::deriveMessages(evs).size();
  CHECK(before_msgs >= 5);

  CHECK(loop.compactHistory("Summary of turns 1-2").ok());
  auto after_evs = loop.eventsSnapshot();
  const size_t after_msgs = dsh::agent::deriveMessages(after_evs).size();
  CHECK(after_msgs < before_msgs);
}

void testLruSessionManager() {
  TempDir tmp;
  auto store = std::make_shared<dsh::compat::SessionStore>(tmp.path / "sessions");
  auto att = std::make_shared<dsh::compat::AttachmentStore>(tmp.path);
  auto bus = std::make_shared<dsh::EventBus>();
  auto creds = std::make_shared<dsh::compat::CredentialStore>(tmp.path);
  auto registry = std::make_shared<dsh::llm::ProviderRegistry>(dsh::net::createDefaultHttpTransport(), creds);
  auto tools = std::make_shared<dsh::agent::ToolRegistry>();

  dsh::agent::SessionManager mgr(store, registry, tools, att, bus, 2);

  std::vector<std::filesystem::path> paths;
  for (int i = 0; i < 4; ++i) {
    dsh::compat::SessionHeader h;
    h.id = "lru-sess-" + std::to_string(i);
    h.created_at_ms = 1000 + i;
    auto wh = store->createSession(h);
    CHECK(wh.ok());
    paths.push_back(wh.value().logPath());
    wh.value().close();
  }

  for (const auto& p : paths) {
    CHECK(mgr.openColdRead(p).ok());
  }
  // 严格遵守 LRU 上限 = 2，不让非活跃大日志撑爆内存
  CHECK(mgr.residentCount() == 2);
}

void testProviderSerialization() {
  dsh::llm::GenerateRequest req;
  req.selection = {"deepseek-messages", "deepseek-reasoner", "high", 4096, std::nullopt};
  req.system_prompt = "Sys prompt";
  dsh::llm::Message u;
  u.role = dsh::llm::Message::Role::User;
  u.content.push_back({dsh::llm::ContentBlock::Type::Text, "Hi", {}, {}, {}, {}, {}, {}});
  req.messages.push_back(u);

  auto ds_body = dsh::llm::ProviderRegistry::serializeDeepSeekMessagesBody(req);
  CHECK(ds_body["thinking"]["type"] == "enabled");
  CHECK(ds_body["output_config"]["effort"] == "high");
  CHECK(ds_body["system"] == "Sys prompt");

  auto oai_body = dsh::llm::ProviderRegistry::serializeOpenAiCompletionsBody(req);
  CHECK(oai_body["messages"].size() == 2);
  CHECK(oai_body["messages"][0]["role"] == "system");

  // 验证 Gemini API (google-generative-ai) 请求序列化（systemInstruction / thinkingConfig / tools / functionResponse）
  dsh::llm::GenerateRequest greq;
  greq.selection = {"google", "gemini-2.5-pro", "high", 8192, 0.3};
  greq.system_prompt = "You are Gemini";
  dsh::llm::Message gu;
  gu.role = dsh::llm::Message::Role::User;
  gu.content.push_back({dsh::llm::ContentBlock::Type::Text, "Inspect image", {}, {}, {}, {}, {}, {}});
  gu.content.push_back({dsh::llm::ContentBlock::Type::Image, "AAAA", {}, {}, {}, {}, "image/png", {}});
  greq.messages.push_back(gu);
  dsh::llm::Message ga;
  ga.role = dsh::llm::Message::Role::Assistant;
  ga.content.push_back({dsh::llm::ContentBlock::Type::ToolCall, {}, {}, "call_g1", "read_file", R"({"path":"a.txt"})", {}, {}});
  greq.messages.push_back(ga);
  dsh::llm::Message gt;
  gt.role = dsh::llm::Message::Role::Tool;
  gt.tool_call_id = "call_g1";
  gt.content.push_back({dsh::llm::ContentBlock::Type::Text, "file-body", {}, {}, {}, {}, {}, {}});
  greq.messages.push_back(gt);
  greq.tools.push_back({"read_file", "Read a file", {{"type", "object"}, {"additionalProperties", false}}});

  auto gem_body = dsh::llm::ProviderRegistry::serializeGeminiBody(greq, "high");
  CHECK(gem_body["systemInstruction"]["parts"][0]["text"] == "You are Gemini");
  CHECK(gem_body["generationConfig"]["maxOutputTokens"] == 8192);
  CHECK(gem_body["generationConfig"]["thinkingConfig"]["includeThoughts"] == true);
  CHECK(gem_body["generationConfig"]["thinkingConfig"]["thinkingLevel"] == "HIGH");
  CHECK(gem_body["contents"].size() == 3);
  CHECK(gem_body["contents"][0]["parts"][1]["inlineData"]["mimeType"] == "image/png");
  CHECK(gem_body["contents"][1]["role"] == "model");
  CHECK(gem_body["contents"][1]["parts"][0]["functionCall"]["name"] == "read_file");
  CHECK(gem_body["contents"][2]["parts"][0]["functionResponse"]["name"] == "read_file");
  CHECK(!gem_body["tools"][0]["functionDeclarations"][0]["parameters"].contains("additionalProperties"));

  // 验证 Gemini SSE 流解析（thought + text + functionCall + usageMetadata + finishReason）
  dsh::llm::GeminiSseState gst;
  std::string got_thought, got_text, got_tool_name, got_tool_args, got_finish;
  int64_t got_in_tok = 0, got_out_tok = 0, got_reason_tok = 0;
  auto cb = [&](const dsh::llm::StreamChunk& c) {
    if (c.kind == dsh::llm::StreamChunk::Kind::ReasoningDelta) got_thought += c.text;
    else if (c.kind == dsh::llm::StreamChunk::Kind::TextDelta) got_text += c.text;
    else if (c.kind == dsh::llm::StreamChunk::Kind::ToolCallStart) got_tool_name = c.tool_name;
    else if (c.kind == dsh::llm::StreamChunk::Kind::ToolCallDelta) got_tool_args += c.text;
    else if (c.kind == dsh::llm::StreamChunk::Kind::Usage && c.usage.has_value()) {
      got_in_tok = c.usage->input_tokens;
      got_out_tok = c.usage->output_tokens;
      got_reason_tok = c.usage->reasoning_tokens;
    } else if (c.kind == dsh::llm::StreamChunk::Kind::FinishReason) {
      got_finish = c.finish_reason;
    }
  };
  dsh::net::SseEvent ev1;
  ev1.data = R"({"candidates":[{"content":{"parts":[{"thought":true,"text":"plan..."},{"text":"Hello "},{"functionCall":{"name":"read_file","args":{"path":"a.txt"}}}]},"finishReason":"STOP"}],"usageMetadata":{"promptTokenCount":120,"candidatesTokenCount":45,"thoughtsTokenCount":12}})";
  dsh::llm::ProviderRegistry::parseGeminiSseEvent(ev1, cb, gst);
  CHECK(got_thought == "plan...");
  CHECK(got_text == "Hello ");
  CHECK(got_tool_name == "read_file");
  CHECK(got_tool_args.find("a.txt") != std::string::npos);
  // 对齐原版 pi-ai google-generative-ai.js：output_tokens 包含 candidatesTokenCount(45) + thoughtsTokenCount(12) = 57
  CHECK(got_in_tok == 120 && got_out_tok == 57 && got_reason_tok == 12);
  CHECK(got_finish == "tool_calls");

  // 验证 RetryPolicy 配置解析（normal / always + jitter + retryable_codes）
  dsh::compat::RetryPolicyConfig rpc;
  rpc.mode = "normal";
  rpc.max_retries = 7;
  rpc.retryable_codes = {"RATE_LIMIT", "QUOTA"};
  rpc.initial_delay_ms = 250;
  rpc.max_delay_ms = 12000;
  rpc.jitter_ratio = 0.25;
  auto resolved_rp = dsh::llm::RetryPolicy::fromConfig(rpc);
  CHECK(resolved_rp.mode == "normal");
  CHECK(resolved_rp.max_retries == 7);
  CHECK(resolved_rp.retryable_codes.size() == 2);
  CHECK(resolved_rp.base_delay_ms == 250 && resolved_rp.max_delay_ms == 12000);
  CHECK(resolved_rp.jitter_ratio > 0.24 && resolved_rp.jitter_ratio < 0.26);
}

void testSurfacePositionalReplaceAndV4Repair() {
  using namespace dsh;
  // 1) 验证严格 V4 ToolResultMessage 无顶层 toolName 且 Image 附件带正整数宽高与字节数
  llm::Message tr_sample;
  tr_sample.role = llm::Message::Role::Tool;
  tr_sample.tool_call_id = "c1";
  tr_sample.tool_name = "read";
  tr_sample.content.push_back({llm::ContentBlock::Type::Text, "ok"});
  const auto tr_json = llm::messageToJson(tr_sample);
  CHECK(!tr_json.contains("toolName"));
  CHECK(tr_json["toolCallId"] == "c1");
  CHECK(tr_json["source"]["callId"] == "c1");

  llm::Message img_sample;
  img_sample.role = llm::Message::Role::User;
  llm::ContentBlock ib;
  ib.type = llm::ContentBlock::Type::Image;
  ib.image_hash = "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef";
  ib.image_media_type = "image/png";
  ib.file_bytes = 2048;
  ib.image_width = 800;
  ib.image_height = 600;
  img_sample.content.push_back(ib);
  const auto img_json = llm::messageToJson(img_sample);
  CHECK(img_json["content"][0]["attachment"]["width"] == 800);
  CHECK(img_json["content"][0]["attachment"]["height"] == 600);
  CHECK(img_json["content"][0]["attachment"]["bytes"] == 2048);

  // 2) 验证 SurfaceAccumulator 多轮工具剪枝导致 start_seq > end_seq 时的精确位置替换、nodes[0] 保护与 image/offload
  std::vector<compat::SessionEvent> evs;
  auto pushEv = [&](compat::SessionEvent e) {
    e.seq = static_cast<compat::SessionSeq>(evs.size());
    e.time_ms = 1000 + static_cast<int64_t>(e.seq);
    evs.push_back(std::move(e));
  };

  pushEv({"turn/start", 0, 0, {{"turn", 1}}});
  pushEv({"step/start", 0, 0, {{"turn", 1}, {"step", 1}}});
  {
    compat::SessionEvent sys{"system/message", 0, 0,
                             {{"turn", 1}, {"step", 1}, {"message", {{"id", "sys-0"}, {"role", "system"}, {"source", {{"kind", "system-prompt"}}}, {"content", nlohmann::json::array({{{"type", "text"}, {"text", "Base System"}}})}}}}};
    sys.surface_op = true;
    pushEv(std::move(sys));  // seq = 2 (protected head)
  }
  {
    compat::SessionEvent u{"user/message", 0, 0, img_json};
    u.surface_op = true;
    pushEv(std::move(u));  // seq = 3
  }
  {
    compat::SessionEvent a{"assistant/message", 0, 0,
                           {{"turn", 1}, {"step", 1}, {"stream", nlohmann::json::array()}, {"message", {{"id", "asst-1"}, {"role", "assistant"}, {"source", {{"kind", "model"}, {"provider", "deepseek-official"}, {"model", "deepseek-chat"}}}, {"content", nlohmann::json::array({{{"type", "tool-call"}, {"id", "c1"}, {"name", "read"}, {"arguments", "{}"}}})}}}}};
    a.surface_op = true;
    pushEv(std::move(a));  // seq = 4
  }
  pushEv({"tool/call", 0, 0, {{"turn", 1}, {"step", 1}, {"callId", "c1"}, {"name", "read"}, {"arguments", "{}"}}});  // seq = 5
  {
    compat::SessionEvent tr{"tool/result", 0, 0,
                            {{"turn", 1}, {"step", 1}, {"message", tr_json}}};
    tr.surface_op = true;
    pushEv(std::move(tr));  // seq = 6
  }
  pushEv({"step/end", 0, 0, {{"turn", 1}, {"step", 1}}});  // seq = 7
  pushEv({"step/start", 0, 0, {{"turn", 1}, {"step", 2}}});  // seq = 8
  {
    compat::SessionEvent a2{"assistant/message", 0, 0,
                            {{"turn", 1}, {"step", 2}, {"stream", nlohmann::json::array()}, {"message", {{"id", "asst-2"}, {"role", "assistant"}, {"source", {{"kind", "model"}, {"provider", "deepseek-official"}, {"model", "deepseek-chat"}}}, {"content", nlohmann::json::array({{{"type", "text"}, {"text", "Done"}}})}}}}};
    a2.surface_op = true;
    pushEv(std::move(a2));  // seq = 9
  }
  // 先对 seq=3 的 user/message 图片执行 offload，再对 seq=3 之后做剪枝使前部节点 seq > 尾部节点 seq
  pushEv({"image/offload", 0, 0, {{"targets", nlohmann::json::array({{{"seq", 3}, {"imageIndexes", nlohmann::json::array({0})}}})}}});  // seq = 10
  pushEv({"compaction/prune", 0, 0, {{"shadowedRange", {{"start", 6}, {"end", 6}}}, {"shadowedSeqs", nlohmann::json::array({6})}, {"shadowedTokenCount", 500}}});  // seq = 11
  {
    compat::SessionEvent pruned{"tool/result", 0, 0, {{"turn", 1}, {"step", 2}, {"message", tr_json}}};
    pruned.surface_op = compat::SurfaceReplace{6, 6};
    pruned.source_event_seqs = {6};
    pushEv(std::move(pruned));  // seq = 12 (位于 seq=4 与 seq=9 之间，使得当前 surface 为 [2, 3, 4, 12, 9])
  }
  // 现在对 [12..9] 执行二次范围替换（start_seq=12 > end_seq=9！）
  pushEv({"compaction/start", 0, 0, {{"compactionId", "cmp-1"}, {"turn", 1}}});  // seq = 13
  pushEv({"compaction/summary", 0, 0, {{"compactionId", "cmp-1"}, {"turn", 1}, {"summary", nlohmann::json::array({{{"type", "text"}, {"text", "summary"}}})}, {"shadowedRange", {{"start", 12}, {"end", 9}}}, {"shadowedSeqs", nlohmann::json::array({12, 9})}}});  // seq = 14
  {
    compat::SessionEvent ck{"user/message", 0, 0,
                            {{"id", "ck-1"}, {"role", "user"}, {"source", {{"kind", "compact-checkpoint"}, {"compactionId", "cmp-1"}}}, {"content", nlohmann::json::array({{{"type", "text"}, {"text", "checkpoint"}}})}}};
    ck.surface_op = compat::SurfaceReplace{12, 9};
    ck.source_event_seqs = {12, 9};
    pushEv(std::move(ck));  // seq = 15
  }
  pushEv({"compaction/end", 0, 0, {{"compactionId", "cmp-1"}, {"turn", 1}}});  // seq = 16
  pushEv({"step/end", 0, 0, {{"turn", 1}, {"step", 2}}});  // seq = 17
  pushEv({"turn/end", 0, 0, {{"turn", 1}, {"reason", {{"kind", "completed"}}}}});  // seq = 18

  auto v4_ok = agent::validateV4Lifecycle(evs);
  CHECK(v4_ok.ok());

  const auto surface_nodes = agent::buildSurfaceNodes(evs);
  CHECK(surface_nodes.size() == 4);
  if (surface_nodes.size() == 4) {
    CHECK(surface_nodes[0].seq == 2 && surface_nodes[0].event_type == "system/message");
    CHECK(surface_nodes[1].seq == 3 && surface_nodes[1].message.content[0].image_offloaded);
    CHECK(surface_nodes[2].seq == 4);
    CHECK(surface_nodes[3].seq == 15);
  }

  // 3) 模拟第 2 轮中途崩溃（同时遗留已启动与未启动的 tool-call），测试闭合器与安全分叉
  const size_t completed_len = evs.size();
  pushEv({"turn/start", 0, 0, {{"turn", 2}}});
  pushEv({"step/start", 0, 0, {{"turn", 2}, {"step", 1}}});
  {
    compat::SessionEvent a3{"assistant/message", 0, 0,
                            {{"turn", 2}, {"step", 1}, {"stream", nlohmann::json::array()}, {"message", {{"id", "asst-3"}, {"role", "assistant"}, {"source", {{"kind", "model"}, {"provider", "deepseek-official"}, {"model", "deepseek-chat"}}}, {"content", nlohmann::json::array({
                                {{"type", "tool-call"}, {"id", "call_started"}, {"name", "read"}, {"arguments", "{}"}},
                                {{"type", "tool-call"}, {"id", "call_not_started"}, {"name", "glob"}, {"arguments", "{}"}}
                            })}}}}};
    a3.surface_op = true;
    pushEv(std::move(a3));
  }
  pushEv({"tool/call", 0, 0, {{"turn", 2}, {"step", 1}, {"callId", "call_started"}, {"name", "read"}, {"arguments", "{}"}}});

  CHECK(agent::completedTurnPrefixCount(evs) == completed_len);
  const auto fork_seed = compat::SessionStore::buildForkSeed(evs, agent::completedTurnPrefixCount(evs), 5000);
  CHECK(fork_seed.size() == completed_len + 1);
  CHECK(agent::validateV4Lifecycle(fork_seed).ok());

  const auto closers = agent::computeInterruptedTurnClosers(evs, static_cast<compat::SessionSeq>(evs.size()), 6000);
  CHECK(closers.size() == 4);  // 2 tool/result + step/end + turn/end
  for (const auto& c : closers) evs.push_back(c);
  auto repaired_ok = agent::validateV4Lifecycle(evs);
  if (!repaired_ok.ok()) {
    std::cerr << "validateV4Lifecycle error: " << repaired_ok.error().message << "\n";
  }
  CHECK(repaired_ok.ok());
}

void testPhase2LoopMeterPromptAndCompaction() {
  using namespace dsh;
  // 1) TokenMeter：验证动态阈值公式与服务端 usage 锚点增量计量
  CHECK(agent::computeAutoCompactTrigger(128000, 8000, 0) == 96000);
  CHECK(agent::computeAutoCompactTrigger(128000, 8000, 50000) == 50000);

  // 2) SystemPrompt：验证 {{provider}}/{{model}} 插值与多段增量对账
  CHECK(agent::interpolatePromptVariables("Route={{provider}}/{{model}}",
                                          {{"provider", "deepseek-official"}, {"model", "deepseek-chat"}}) ==
        "Route=deepseek-official/deepseek-chat");

  // 3) AgentLoop 全链路：验证双队列收件箱拼接、同歩 llm/retry 恢复、上下文溢出流式压缩与 V4 严格生命周期校验
  TempDir tmp;
  auto store = std::make_shared<compat::SessionStore>(tmp.path / "sessions");
  auto att = std::make_shared<compat::AttachmentStore>(tmp.path);
  auto bus = std::make_shared<EventBus>();
  auto creds = std::make_shared<compat::CredentialStore>(tmp.path);
  auto registry = std::make_shared<llm::ProviderRegistry>(net::createDefaultHttpTransport(), creds);
  auto mock = std::make_shared<MockProvider>();

  // Turn 1 Step 1 Attempt 1：返回瞬态 RATE_LIMIT 错误 -> 触发同歩 llm/retry -> llm/retry-started
  mock->steps.push_back([](const llm::GenerateRequest& req, const llm::ChunkCallback&, std::stop_token) {
    CHECK(req.disable_internal_retry);
    Error err = Error::make(ErrorDomain::Llm, "RATE_LIMIT", "429 transient rate limit", true);
    err.retry_after_ms = 5;
    return err;
  });
  // Turn 1 Step 1 Attempt 2：成功调用 echo 工具并回传服务端 usage 锚点
  mock->steps.push_back([](const llm::GenerateRequest&, const llm::ChunkCallback& cb, std::stop_token) {
    cb({llm::StreamChunk::Kind::ToolCallStart, 10, 0, "", "c_echo_1", "echo", std::nullopt, ""});
    cb({llm::StreamChunk::Kind::ToolCallDelta, 12, 0, R"({"msg":"alpha"})", "c_echo_1", "echo", std::nullopt, ""});
    cb({llm::StreamChunk::Kind::Usage, 14, 0, "", "", "", llm::TokenUsage{4200, 80, 3000, 0}, ""});
    cb({llm::StreamChunk::Kind::FinishReason, 15, 0, "", "", "", std::nullopt, "tool_calls"});
    return Result<void>::success();
  });
  // Turn 1 Step 2：回答完毕
  mock->steps.push_back([](const llm::GenerateRequest&, const llm::ChunkCallback& cb, std::stop_token) {
    cb({llm::StreamChunk::Kind::TextDelta, 20, 0, "Turn 1 finished.", "", "", std::nullopt, ""});
    cb({llm::StreamChunk::Kind::Usage, 22, 0, "", "", "", llm::TokenUsage{4500, 40, 4000, 0}, ""});
    cb({llm::StreamChunk::Kind::FinishReason, 25, 0, "", "", "", std::nullopt, "stop"});
    return Result<void>::success();
  });

  // Turn 2 Step 1 Attempt 1：模拟 CONTEXT_LENGTH_EXCEEDED -> 触发同歩流式 LLM 8 段摘要压缩（消耗下一个 step 生成摘要）后重试成功
  mock->steps.push_back([](const llm::GenerateRequest&, const llm::ChunkCallback&, std::stop_token) {
    return Error::make(ErrorDomain::Llm, "CONTEXT_LENGTH_EXCEEDED", "maximum context length exceeded", false);
  });
  // 流式摘要调用（复用前缀 KV Cache）
  mock->steps.push_back([](const llm::GenerateRequest& req, const llm::ChunkCallback& cb, std::stop_token) {
    CHECK(!req.messages.empty());
    CHECK(req.messages.back().content[0].text.find("## Primary Request and Intent") != std::string::npos);
    cb({llm::StreamChunk::Kind::TextDelta, 30, 0,
        "## Primary Request and Intent\n- Test echo alpha\n\n## Key Technical Concepts\n- V4\n\n"
        "## Files and Code\n- (none)\n\n## Errors and Fixes\n- (none)\n\n## Pending Jobs\n- (none)\n\n"
        "## Current Work\n- Turn 2\n\n## Next Step\n- Answer Turn 2\n\n## Critical Context\n- Preserved",
        "", "", std::nullopt, ""});
    cb({llm::StreamChunk::Kind::FinishReason, 35, 0, "", "", "", std::nullopt, "stop"});
    return Result<void>::success();
  });
  // Turn 2 Step 1 Attempt 2（压缩后重试）：检查 compact-checkpoint 已生效并正常回复
  bool saw_checkpoint_after_overflow = false;
  mock->steps.push_back([&](const llm::GenerateRequest& req, const llm::ChunkCallback& cb, std::stop_token) {
    for (const auto& m : req.messages) {
      for (const auto& b : m.content) {
        if (b.text.find("<compacted-summary>") != std::string::npos) {
          saw_checkpoint_after_overflow = true;
        }
      }
    }
    cb({llm::StreamChunk::Kind::TextDelta, 40, 0, "Recovered after overflow!", "", "", std::nullopt, ""});
    cb({llm::StreamChunk::Kind::FinishReason, 45, 0, "", "", "", std::nullopt, "stop"});
    return Result<void>::success();
  });

  registry->registerProvider(mock);
  auto tools = std::make_shared<agent::ToolRegistry>();
  tools->registerTool(std::make_shared<EchoTool>("echo", false));

  compat::SessionHeader hdr;
  hdr.id = "phase2-sess";
  hdr.created_at_ms = 2000;
  hdr.cwd = utf::wideToUtf8(tmp.path.wstring());
  auto wh = store->createSession(hdr);
  CHECK(wh.ok());

  agent::AgentOptions opts;
  opts.selection = {"mock", "mock-1", "off", 2048, std::nullopt};
  opts.workspace_root = *hdr.cwd;
  agent::AgentLoop loop(std::move(wh.value()), {}, registry, tools, att, bus, opts);

  // 验证排队消息原位替换与撤回均写入 agent/inbox/spliced，且多条 NextTurn 消息严格逐轮独立执行
  const std::string q1 = loop.enqueueMessage("First prompt draft");
  const std::string q_drop = loop.enqueueMessage("Drop me");
  const std::string q2 = loop.enqueueMessage("Second turn after overflow");
  CHECK(loop.replaceQueuedMessage(q1, "First prompt final").value());
  CHECK(loop.removeQueuedMessage(q_drop).value());
  (void)q2;

  auto run_ok = loop.runPendingTurns();
  CHECK(run_ok.ok());
  CHECK(saw_checkpoint_after_overflow);

  const auto evs = loop.eventsSnapshot();
  const auto measured = agent::measureConversationTokens(evs);
  CHECK(measured.total_tokens > 0);

  int retry_count = 0;
  int retry_started_count = 0;
  int spliced_count = 0;
  int llm_compaction_count = 0;
  int turn_starts = 0;
  for (const auto& ev : evs) {
    if (ev.type == "llm/retry") ++retry_count;
    if (ev.type == "llm/retry-started") ++retry_started_count;
    if (ev.type == "agent/inbox/spliced") ++spliced_count;
    if (ev.type == "turn/start") ++turn_starts;
    if (ev.type == "compaction/summary" && ev.data.value("llmStreamCall", false)) ++llm_compaction_count;
  }
  CHECK(retry_count == 1 && retry_started_count == 1);
  // 3 次入队 + 1 次替换 + 1 次撤回 + 2 次轮首认领 = 7 条持久化 agent/inbox/spliced 事件
  CHECK(spliced_count == 7);
  CHECK(llm_compaction_count == 1);
  CHECK(turn_starts == 2);

  // 验证配对平衡切分绝不拆散同组 tool-call 与 tool/result，且整份真实运行日志 100% 通过 V4 生命周期校验器
  auto v4_res = agent::validateV4Lifecycle(evs);
  if (!v4_res.ok()) {
    std::cerr << "Phase 2 V4 validation error: " << v4_res.error().message << "\n";
  }
  CHECK(v4_res.ok());
}

void testFeedbackPersistenceAndAutoApprovalPolicy() {
  using namespace dsh;
  TempDir tmp;
  auto store = std::make_shared<compat::SessionStore>(tmp.path / "sessions");
  auto att = std::make_shared<compat::AttachmentStore>(tmp.path);
  auto bus = std::make_shared<EventBus>();
  auto creds = std::make_shared<compat::CredentialStore>(tmp.path);
  auto registry = std::make_shared<llm::ProviderRegistry>(net::createDefaultHttpTransport(), creds);

  std::vector<std::string> call_args = {
      R"({"command":"git status"})",
      R"({"command":"rm -rf /tmp/danger"})",
      R"({"command":"git status"})",
      R"({"command":"git status","sandbox_permissions":"danger-full-access","justification":"need host access"})",
      R"({"command":"git status"})",
      R"({"command":"rm -rf /tmp/danger","sandbox_permissions":"danger-full-access","justification":"cleanup"})",
  };
  auto mock = std::make_shared<MockProvider>();
  for (size_t i = 0; i < call_args.size(); ++i) {
    const std::string arg = call_args[i];
    const std::string cid = "call-" + std::to_string(i);
    mock->steps.push_back([arg, cid](const llm::GenerateRequest&, const llm::ChunkCallback& cb, std::stop_token) {
      cb({llm::StreamChunk::Kind::ToolCallStart, 10, 0, "", cid, "bash", std::nullopt, ""});
      cb({llm::StreamChunk::Kind::ToolCallDelta, 12, 0, arg, cid, "bash", std::nullopt, ""});
      cb({llm::StreamChunk::Kind::FinishReason, 15, 0, "", "", "", std::nullopt, "tool_calls"});
      return Result<void>::success();
    });
    mock->steps.push_back([](const llm::GenerateRequest&, const llm::ChunkCallback& cb, std::stop_token) {
      cb({llm::StreamChunk::Kind::TextDelta, 20, 0, "ok", "", "", std::nullopt, ""});
      cb({llm::StreamChunk::Kind::FinishReason, 25, 0, "", "", "", std::nullopt, "stop"});
      return Result<void>::success();
    });
  }
  registry->registerProvider(mock);

  auto tools = std::make_shared<agent::ToolRegistry>();
  tools->registerTool(std::make_shared<EchoTool>("bash", true));

  compat::SessionHeader hdr;
  hdr.id = "feedback-auto-sess";
  hdr.created_at_ms = 3000;
  hdr.cwd = utf::wideToUtf8(tmp.path.wstring());
  auto wh = store->createSession(hdr);
  CHECK(wh.ok());

  agent::AgentOptions opts;
  opts.selection = {"mock", "mock-1", "off", 2048, std::nullopt};
  opts.workspace_root = *hdr.cwd;
  opts.sandbox_mode = agent::SandboxMode::WorkspaceWrite;
  opts.approval_policy = "auto";
  agent::AgentLoop loop(std::move(wh.value()), {}, registry, tools, att, bus, opts);

  int approval_asks = 0;
  loop.setApprovalCallback([&](const agent::ToolPreExecuteContext&, std::string&) {
    ++approval_asks;
    return true;
  });

  // 1) auto 模式下安全命令自动放行
  loop.enqueueMessage("run safe");
  CHECK(loop.runPendingTurns().ok());
  CHECK(approval_asks == 0);

  // 2) auto 模式下高危删除命令触发人工审批
  loop.enqueueMessage("run danger");
  CHECK(loop.runPendingTurns().ok());
  CHECK(approval_asks == 1);

  // 3) 对齐原版：WorkspaceWrite + on-request 下普通沙箱命令不弹窗，仅显式提权 sandbox_permissions 才弹窗
  loop.setApprovalPolicy("on-request");
  loop.enqueueMessage("run safe sandboxed on-request");
  CHECK(loop.runPendingTurns().ok());
  CHECK(approval_asks == 1);

  loop.enqueueMessage("run escalated on-request");
  CHECK(loop.runPendingTurns().ok());
  CHECK(approval_asks == 2);

  // 4) ReadOnly 模式下即使 approval_policy=auto 也必须拦截并人工审批
  loop.setSandboxMode(agent::SandboxMode::ReadOnly);
  loop.setApprovalPolicy("auto");
  loop.enqueueMessage("run safe readonly");
  CHECK(loop.runPendingTurns().ok());
  CHECK(approval_asks == 3);

  // 5) DangerFullAccess 下即使显式带 sandbox_permissions="danger-full-access" 也无需人工审批直接放行
  loop.setSandboxMode(agent::SandboxMode::DangerFullAccess);
  loop.setApprovalPolicy("on-request");
  loop.enqueueMessage("run danger full-access");
  CHECK(loop.runPendingTurns().ok());
  CHECK(approval_asks == 3);

  // 6) 验证 recordMessageFeedback 原子写入 category/note 及撤回事件（对齐原版 DSH item 结构）
  CHECK(loop.recordMessageFeedback("asst-fb-1", -1, {"task-result"}, "missing detail").ok());
  CHECK(loop.recordMessageFeedback("asst-fb-1", 0).ok());
  const auto evs = loop.eventsSnapshot();
  bool saw_put = false;
  bool saw_del = false;
  for (const auto& ev : evs) {
    if (ev.type == "feedback/message-put" && ev.data.contains("item") && ev.data["item"].is_object()) {
      const auto& item = ev.data["item"];
      if (item.value("messageId", "") == "asst-fb-1") {
        saw_put = (item.value("rating", "") == "negative" &&
                   item.value("category", "") == "task-result" &&
                   item.value("note", "") == "missing detail" &&
                   !item.value("version", "").empty());
      }
    }
    if (ev.type == "feedback/message-delete" && ev.data.value("messageId", "") == "asst-fb-1") {
      saw_del = true;
    }
  }
  CHECK(saw_put);
  CHECK(saw_del);
}

}  // namespace

int main() {
  testMultiStepToolLoopAndPlanMode();
  testLruSessionManager();
  testProviderSerialization();
  testSurfacePositionalReplaceAndV4Repair();
  testPhase2LoopMeterPromptAndCompaction();
  testFeedbackPersistenceAndAutoApprovalPolicy();

  if (g_failures == 0) {
    std::cout << "[PASS] All M2 dsh_llm & dsh_agent tests passed!\n";
    return 0;
  }
  std::cerr << "[FAIL] " << g_failures << " assertion(s) failed.\n";
  return 1;
}
