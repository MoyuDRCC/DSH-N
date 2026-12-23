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
#include <chrono>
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
    m.context_window = 128000;
    dsh::compat::ModelDefinition small;
    small.id = "mock-small";
    small.name = "Mock Small";
    small.context_window = 32000;
    small.max_tokens = 2048;
    return {"mock", "Mock Provider", "mock", {m, small}, 128000};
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
  CHECK(gem_body["generationConfig"]["thinkingConfig"]["thinkingBudget"] == 32768);
  CHECK(!gem_body["generationConfig"]["thinkingConfig"].contains("thinkingLevel"));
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
  // 验证 Google Generative AI 用量归集：output_tokens 包含 candidatesTokenCount(45) + thoughtsTokenCount(12) = 57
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
  // WP2.3A：ContextGovConfig 完整政策默认/传播入口/精确路由/无效整行禁用。
  {
    agent::ContextGovConfig defaults;
    CHECK(defaults.compaction_config_valid && defaults.compaction_auto &&
              compat::validateCompactionBasicConfig(compat::CompactionBasicConfig{}).empty());
    CHECK(defaults.compaction.threshold_ratio == 0.8 && defaults.headroom_tokens == 65536 &&
              defaults.summary_max_tokens == 65536 && defaults.compaction.quote_tokens == 32768 &&
              defaults.compaction.max_overflow_retries == 1 && defaults.retain_recent_tokens == 20000);

    compat::CompactionBasicConfig raw;
    raw.threshold_ratio = 0.65;
    raw.headroom_tokens = 9000;
    raw.max_tokens = 8000;
    raw.retain_tail = true;
    raw.retain_tokens = 1111;
    raw.quote_tokens = 2048;
    raw.quote_before_summary = true;
    raw.include_failed_tool_calls = true;
    raw.summarization_provider = "deepseek-official";
    raw.summarization_model = "deepseek-flash";
    raw.max_summary_omissions = 2;
    raw.max_pressure_failures = 2;
    raw.max_overflow_retries = 0;
    raw.auto_enabled = false;
    compat::CompactionModelPolicyConfig mp;
    mp.provider = "p";
    mp.model = "m";
    mp.threshold_ratio = 0.7;
    mp.retain_tail = false;
    mp.quote_tokens = 1024;
    raw.model_policies.push_back(mp);
    agent::ContextGovConfig cfg;
    agent::applyCompactionBasicConfig(cfg, raw);
    CHECK(cfg.compaction_config_valid && cfg.compaction_config_error.empty() && !cfg.compaction_auto);
    CHECK(cfg.headroom_tokens == 9000 && cfg.summary_max_tokens == 8000);
    CHECK(cfg.compaction.threshold_ratio == 0.65 && cfg.compaction.retain_tail && cfg.compaction.retain_tokens == 1111 &&
              !cfg.compaction.retain_ratio.has_value());
    CHECK(cfg.compaction.quote_before_summary && cfg.compaction.include_failed_tool_calls &&
              cfg.compaction.summarization_provider == "deepseek-official" && cfg.compaction.summarization_model == "deepseek-flash");
    CHECK(cfg.compaction_model_policies.size() == 1);
    const auto& picked = agent::resolveCompactionPolicy(cfg, "p", "m");
    CHECK(picked.threshold_ratio == 0.7 && !picked.retain_tail && picked.quote_tokens == 1024);
    CHECK(picked.summary_limit_threshold_chars == 2048);  // 模型未覆盖的限额继承全局默认
    const auto& global = agent::resolveCompactionPolicy(cfg, "p", "other");
    CHECK(global.threshold_ratio == 0.65 && global.quote_tokens == 2048);

    // DSH-N 原生 autoCompactTokens 独立保留：A 不写入 compaction-basic，也不被政策解析覆盖。
    cfg.auto_compact_trigger_tokens = 4321;
    agent::applyCompactionBasicConfig(cfg, raw);
    CHECK(cfg.auto_compact_trigger_tokens == 4321);

    // 无效行：不得部分生效；重置为默认并标记自动压缩不可用。
    agent::ContextGovConfig invalid_cfg = cfg;
    agent::applyCompactionBasicConfig(invalid_cfg, raw, false, "compaction-basic configuration is invalid");
    CHECK(!invalid_cfg.compaction_config_valid && !invalid_cfg.compaction_auto);
    CHECK(invalid_cfg.compaction_config_error.find("invalid") != std::string::npos);
    CHECK(invalid_cfg.headroom_tokens == 65536 && invalid_cfg.summary_max_tokens == 65536);
    CHECK(invalid_cfg.compaction_model_policies.empty() && invalid_cfg.compaction.threshold_ratio == 0.8 &&
              !invalid_cfg.compaction.retain_tokens.has_value() && invalid_cfg.compaction.quote_tokens == 32768);
    // 原生 autoCompactTokens 覆盖保持在旧字段；不应出现在 CompactionBasicConfig/子块。
    CHECK(invalid_cfg.auto_compact_trigger_tokens == 4321);
  }

  // 1) TokenMeter：验证动态阈值公式（headroomTokens=65536）与服务端 usage 锚点增量计量
  CHECK(agent::computeAutoCompactTrigger(128000, 8000, 0) == 54464);
  CHECK(agent::computeAutoCompactTrigger(512000, 128000, 0) == 318464);
  CHECK(agent::computeAutoCompactTrigger(128000, 8000, 50000) == 50000);
  CHECK(agent::computeAutoCompactTrigger(32000, 4096, 0) == 22323);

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
  // 流式摘要调用（复用前缀 KV Cache，校验摘要指令与 65536 输出上限）
  mock->steps.push_back([](const llm::GenerateRequest& req, const llm::ChunkCallback& cb, std::stop_token) {
    CHECK(!req.messages.empty());
    CHECK(req.selection.max_tokens == 65536);
    CHECK(req.messages.back().content[0].text.find("CONTEXT CHECKPOINT COMPACTION") != std::string::npos);
    cb({llm::StreamChunk::Kind::TextDelta, 30, 0,
        "## Current Progress\n- Test echo alpha\n- Next: answer Turn 2",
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

  // 无效 compaction-basic 整行：自动压缩停用；手动 /compact 返回明确错误而不是拿半套政策运行。
  {
    auto bad_hdr = hdr;
    bad_hdr.id = "phase2-invalid-compaction";
    auto bad_wh = store->createSession(bad_hdr);
    CHECK(bad_wh.ok());
    agent::AgentOptions bad_opts;
    bad_opts.selection = {"mock", "mock-1", "off", 2048, std::nullopt};
    bad_opts.workspace_root = *hdr.cwd;
    agent::applyCompactionBasicConfig(bad_opts.context_gov, compat::CompactionBasicConfig{}, false,
                                      "compaction-basic configuration is invalid");
    CHECK(!bad_opts.context_gov.compaction_auto && !bad_opts.context_gov.compaction_config_valid);
    agent::AgentLoop invalid_loop(std::move(bad_wh.value()), {}, registry, tools, att, bus, bad_opts);
    auto invalid_compact = invalid_loop.compactHistory("static summary should not be applied");
    CHECK(!invalid_compact.ok());
    CHECK(invalid_compact.error().code == "COMPACTION_CONFIG_INVALID");
  }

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

  // 1) auto 模式未挂载 auto-review 插件时严格 fail-closed，普通命令也必须走人工审批
  loop.enqueueMessage("run safe");
  CHECK(loop.runPendingTurns().ok());
  CHECK(approval_asks == 1);

  // 2) auto 模式下高危删除命令同样触发人工审批
  loop.enqueueMessage("run danger");
  CHECK(loop.runPendingTurns().ok());
  CHECK(approval_asks == 2);

  // 3) WorkspaceWrite + on-request 下普通沙箱命令不弹窗，仅显式提权 sandbox_permissions 才弹窗
  loop.setApprovalPolicy("on-request");
  loop.enqueueMessage("run safe sandboxed on-request");
  CHECK(loop.runPendingTurns().ok());
  CHECK(approval_asks == 2);

  loop.enqueueMessage("run escalated on-request");
  CHECK(loop.runPendingTurns().ok());
  CHECK(approval_asks == 3);

  // 4) ReadOnly 模式下即使 approval_policy=auto 也必须 fail-closed 拦截并人工审批
  loop.setSandboxMode(agent::SandboxMode::ReadOnly);
  loop.setApprovalPolicy("auto");
  loop.enqueueMessage("run safe readonly");
  CHECK(loop.runPendingTurns().ok());
  CHECK(approval_asks == 4);

  // 5) DangerFullAccess 下即使显式带 sandbox_permissions="danger-full-access" 也无需人工审批直接放行
  loop.setSandboxMode(agent::SandboxMode::DangerFullAccess);
  loop.setApprovalPolicy("on-request");
  loop.enqueueMessage("run danger full-access");
  CHECK(loop.runPendingTurns().ok());
  CHECK(approval_asks == 4);

  // 6) 验证 recordMessageFeedback 原子写入 category/note 及撤回事件结构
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

// 覆盖重复裁剪内容等价、快照磁盘/压缩载荷严格失败、活跃表面解包失败及并发追加锁外快照
void testPruneIdempotencyAndStrictSnapshotIntegrity() {
  using namespace dsh;
  using namespace dsh::agent;
  using namespace dsh::compat;

  auto makeEv = [](std::string type, std::string id, std::string role, std::string text,
                   std::string tool_call_id = {}) {
    SessionEvent ev;
    ev.type = std::move(type);
    ev.time_ms = 1700000000000LL;
    ev.surface_op = true;
    nlohmann::json msg = {{"id", std::move(id)},
                          {"role", std::move(role)},
                          {"content", {{{"type", "text"}, {"text", std::move(text)}}}}};
    if (!tool_call_id.empty()) msg["toolCallId"] = std::move(tool_call_id);
    ev.data = {{"message", std::move(msg)}};
    return ev;
  };

  // 1) 重复裁剪与无影响替换事件后，逐条消息 JSON、角色、顺序与 Token 必须与原始会话完全一致
  {
    std::vector<SessionEvent> evs;
    SessionSeq seq = 0;
    auto push = [&](SessionEvent e) {
      e.seq = seq++;
      evs.push_back(std::move(e));
    };
    for (int t = 0; t < 25; ++t) {
      push(makeEv("user/message", "u" + std::to_string(t), "user", "turn " + std::to_string(t)));
      push(makeEv("assistant/message", "a1-" + std::to_string(t), "assistant", "call " + std::to_string(t)));
      push(makeEv("tool/result", "tr" + std::to_string(t), "tool",
                  std::string(12 * 1024, static_cast<char>('A' + (t % 26))), "tc" + std::to_string(t)));
      push(makeEv("assistant/message", "a2-" + std::to_string(t), "assistant", "done " + std::to_string(t)));
    }
    SessionEvent repl;
    repl.type = "developer/message";
    repl.time_ms = 1700000000000LL;
    repl.surface_op = SurfaceReplace{1, 15};
    repl.source_event_seqs = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15};
    repl.data = {{"message", {{"id", "repl-1"}, {"role", "developer"}, {"content", {{{"type", "text"}, {"text", "sum"}}}}}}};
    push(std::move(repl));
    push(makeEv("assistant/message", "a-final", "assistant", "final"));

    const auto full_msgs = deriveMessages(evs);
    const auto full_tok = measureConversationTokens(evs, {}, false).total_tokens;

    SessionSeq pruned_below = 0;
    CHECK(pruneShadowedHistoryEvents(evs, &pruned_below));
    CHECK(evs.size() >= 64);

    auto repeat_copy = evs;
    const auto first_msgs = deriveMessages(repeat_copy);
    const auto first_tok = measureConversationTokens(repeat_copy, {}, false).total_tokens;
    CHECK(!pruneShadowedHistoryEvents(repeat_copy, nullptr));
    const auto repeat_msgs = deriveMessages(repeat_copy);
    const auto repeat_tok = measureConversationTokens(repeat_copy, {}, false).total_tokens;
    CHECK(full_msgs.size() == first_msgs.size() && first_msgs.size() == repeat_msgs.size());
    CHECK(full_tok == first_tok && first_tok == repeat_tok);
    for (size_t i = 0; i < std::min(full_msgs.size(), repeat_msgs.size()); ++i) {
      CHECK(llm::messageToJson(full_msgs[i]) == llm::messageToJson(first_msgs[i]));
      CHECK(llm::messageToJson(full_msgs[i]) == llm::messageToJson(repeat_msgs[i]));
    }

    // 追加指向已被遮蔽区间的无影响替换事件后再次裁剪，仍保持逐条等价
    SessionEvent noop_repl;
    noop_repl.seq = seq++;
    noop_repl.type = "developer/message";
    noop_repl.time_ms = 1700000000000LL;
    noop_repl.surface_op = SurfaceReplace{1, 2};
    noop_repl.data = {{"message", {{"id", "repl-noop"}, {"role", "developer"}, {"content", {{{"type", "text"}, {"text", "stale"}}}}}}};
    repeat_copy.push_back(std::move(noop_repl));
    const auto before_noop = deriveMessages(repeat_copy);
    const auto before_noop_tok = measureConversationTokens(repeat_copy, {}, false).total_tokens;
    (void)pruneShadowedHistoryEvents(repeat_copy, nullptr);
    const auto after_noop = deriveMessages(repeat_copy);
    const auto after_noop_tok = measureConversationTokens(repeat_copy, {}, false).total_tokens;
    CHECK(before_noop.size() == after_noop.size() && before_noop_tok == after_noop_tok);
    for (size_t i = 0; i < std::min(before_noop.size(), after_noop.size()); ++i) {
      CHECK(llm::messageToJson(before_noop[i]) == llm::messageToJson(after_noop[i]));
    }
  }

  // 2) 磁盘截断/损坏/缺失时严格拒绝快照，绝不返回裁剪后的残缺内存事件
  {
    TempDir tmp;
    auto store = std::make_shared<SessionStore>(tmp.path);
    SessionHeader hdr;
    hdr.id = "strict-snap-disk";
    hdr.created_at_ms = 1700000000000LL;
    hdr.cwd = tmp.path.string();
    std::filesystem::path log_path;
    {
      auto hres = store->createSession(hdr);
      CHECK(hres.ok());
      if (!hres) return;
      auto h = std::move(hres.value());
      log_path = h.logPath();
      std::vector<SessionEvent> batch;
      for (int i = 0; i < 20; ++i) {
        batch.push_back(makeEv("user/message", "u" + std::to_string(i), "user", "t" + std::to_string(i)));
        batch.push_back(makeEv("assistant/message", "a" + std::to_string(i), "assistant", "s" + std::to_string(i)));
        batch.push_back(makeEv("tool/result", "r" + std::to_string(i), "tool", std::string(12 * 1024, 'X'),
                               "tc" + std::to_string(i)));
        batch.push_back(makeEv("assistant/message", "d" + std::to_string(i), "assistant", "d" + std::to_string(i)));
      }
      SessionEvent repl;
      repl.type = "developer/message";
      repl.time_ms = 1700000000000LL;
      repl.surface_op = SurfaceReplace{1, 20};
      repl.data = {{"message", {{"id", "c1"}, {"role", "developer"}, {"content", {{{"type", "text"}, {"text", "c"}}}}}}};
      batch.push_back(std::move(repl));
      batch.push_back(makeEv("assistant/message", "tail", "assistant", "tail"));
      for (size_t i = 0; i < batch.size(); ++i) batch[i].seq = i;
      CHECK(h.appendEvents(batch).ok());
    }

    auto loaded = store->readSession(log_path);
    auto opened = store->openForWrite(log_path);
    CHECK(loaded.ok() && opened.ok());
    if (!loaded || !opened) return;
    const size_t expected_total = loaded.value().events.size();
    AgentLoop loop(std::move(opened.value()), std::move(loaded.value().events), nullptr, nullptr, nullptr, nullptr,
                   AgentOptions{});
    CHECK(loop.hasPrunedHistoryAt(0));
    auto ok_snap = loop.tryEventsSnapshot();
    CHECK(ok_snap.ok() && ok_snap.value().size() == expected_total);

    std::string orig_bytes;
    {
      std::ifstream ifs(log_path, std::ios::binary);
      orig_bytes.assign((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
    }
    // 截断文件
    {
      std::ofstream ofs(log_path, std::ios::binary | std::ios::trunc);
      ofs.write(orig_bytes.data(), static_cast<std::streamsize>(orig_bytes.size() / 2));
    }
    CHECK(!loop.tryEventsSnapshot().ok());
    CHECK(loop.eventsSnapshot().empty());

    // 破坏格式
    {
      std::ofstream ofs(log_path, std::ios::binary | std::ios::trunc);
      const std::string garbage(orig_bytes.size(), '\xFF');
      ofs.write(garbage.data(), static_cast<std::streamsize>(garbage.size()));
    }
    CHECK(!loop.tryEventsSnapshot().ok());
    CHECK(loop.eventsSnapshot().empty());

    // 删除文件
    std::error_code ec;
    std::filesystem::remove(log_path, ec);
    auto missing = loop.tryEventsSnapshot();
    CHECK(!missing.ok() && missing.error().code == "SESSION_SNAPSHOT_DISK_UNAVAILABLE");
    CHECK(loop.eventsSnapshot().empty());
  }

  // 3) 损坏内存压缩载荷时，严格快照与严格模型投影均报错且磁盘文件保持无损
  {
    TempDir tmp;
    auto store = std::make_shared<SessionStore>(tmp.path);
    SessionHeader hdr;
    hdr.id = "strict-unpack-err";
    hdr.created_at_ms = 1700000000000LL;
    hdr.cwd = tmp.path.string();
    const std::string big_text(32 * 1024, 'Z');
    std::filesystem::path log_path;
    {
      auto hres = store->createSession(hdr);
      CHECK(hres.ok());
      if (!hres) return;
      auto h = std::move(hres.value());
      log_path = h.logPath();
      std::vector<SessionEvent> batch = {makeEv("user/message", "u0", "user", "hi"),
                                         makeEv("tool/result", "r1", "tool", big_text, "tc1")};
      batch[0].seq = 0;
      batch[1].seq = 1;
      CHECK(h.appendEvents(batch).ok());
    }
    auto loaded = store->readSession(log_path);
    auto opened = store->openForWrite(log_path);
    CHECK(loaded.ok() && opened.ok());
    if (!loaded || !opened) return;
    auto init_evs = std::move(loaded.value().events);
    CHECK(SessionStore::packToolResultContent(init_evs[1]));
    for (char& ch : init_evs[1].packed_tool_content) ch ^= 0x5A;

    // 活跃模型投影必须报错而不是产生空正文
    auto derived = tryDeriveMessages(init_evs);
    CHECK(!derived.ok() && derived.error().code == "SESSION_TOOL_UNPACK_FAILED");

    AgentLoop loop(std::move(opened.value()), std::move(init_evs), nullptr, nullptr, nullptr, nullptr, AgentOptions{});
    auto snap = loop.tryEventsSnapshot();
    CHECK(!snap.ok() && snap.error().code == "SESSION_TOOL_UNPACK_FAILED");
    CHECK(loop.eventsSnapshot().empty());

    // 磁盘原文件未被改动
    auto disk = store->readSession(log_path);
    CHECK(disk.ok() && disk.value().events.size() == 2);
    if (disk && disk.value().events.size() == 2) {
      CHECK(disk.value().events[1].data.at("message").at("content").at(0).at("text").get<std::string>() == big_text);
    }
  }

  // 4) 并发追加与锁外固定边界快照交错执行：无半帧、重复或断号
  {
    TempDir tmp;
    auto store = std::make_shared<SessionStore>(tmp.path);
    SessionHeader hdr;
    hdr.id = "concurrent-snap";
    hdr.created_at_ms = 1700000000000LL;
    hdr.cwd = tmp.path.string();
    auto hres = store->createSession(hdr);
    CHECK(hres.ok());
    if (!hres) return;
    auto handle = std::move(hres.value());
    const auto log_path = handle.logPath();
    for (int i = 0; i < 35; ++i) {
      auto e1 = makeEv("user/message", "cu" + std::to_string(i), "user", "m" + std::to_string(i));
      e1.seq = handle.nextSeq();
      auto e2 = makeEv("tool/result", "cr" + std::to_string(i), "tool", std::string(10 * 1024, 'K'),
                       "ctc" + std::to_string(i));
      e2.seq = e1.seq + 1;
      CHECK(handle.appendEvents({std::move(e1), std::move(e2)}).ok());
    }
    SessionEvent repl;
    repl.seq = handle.nextSeq();
    repl.type = "developer/message";
    repl.time_ms = 1700000000000LL;
    repl.surface_op = SurfaceReplace{0, 10};
    repl.data = {{"message", {{"id", "cr-rep"}, {"role", "developer"}, {"content", {{{"type", "text"}, {"text", "c"}}}}}}};
    CHECK(handle.appendEvents({std::move(repl)}).ok());

    auto full_init = store->readSession(log_path);
    CHECK(full_init.ok());
    if (!full_init) return;
    AgentLoop loop(std::move(handle), std::move(full_init.value().events), nullptr, nullptr, nullptr, nullptr,
                   AgentOptions{});
    CHECK(loop.hasPrunedHistoryAt(0));

    std::atomic<bool> writer_done{false};
    std::atomic<bool> any_err{false};
    std::thread writer([&]() {
      for (int i = 0; i < 30; ++i) {
        if (!loop.appendDomainEvent("plugin:test/tick", {{"i", i}})) {
          any_err.store(true);
          break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
      }
      writer_done.store(true);
    });
    int ok_snaps = 0;
    while (!writer_done.load()) {
      auto s = loop.tryEventsSnapshot();
      if (!s) {
        any_err.store(true);
        break;
      }
      for (size_t i = 0; i < s.value().size(); ++i) {
        if (s.value()[i].seq != i) {
          any_err.store(true);
          break;
        }
      }
      ++ok_snaps;
    }
    writer.join();
    CHECK(!any_err.load() && ok_snaps > 0);
  }
}

// 验证 AgentInbox::steerById 与 AgentLoop::steerQueuedMessage 原子迁移、多模态快照与步间插话投递
void testInboxAtomicSteerAndMultimodalSnapshot() {
  using namespace dsh;

  // 1) AgentInbox::steerById 原子性：保留原 id 与多模态块，改写 source=steering，产出双条标准 splice 事件且幂等
  agent::AgentInbox inbox;
  llm::Message mm;
  mm.id = "msg-mm-steer-1";
  mm.role = llm::Message::Role::User;
  mm.source = {{"kind", "user"}};
  mm.content.push_back({llm::ContentBlock::Type::Text, "Inspect diagram and log"});
  llm::ContentBlock img_blk;
  img_blk.type = llm::ContentBlock::Type::Image;
  img_blk.image_hash = "att-img-01";
  img_blk.image_media_type = "image/png";
  img_blk.file_name = "arch.png";
  img_blk.file_bytes = 2048;
  mm.content.push_back(img_blk);
  llm::ContentBlock file_blk;
  file_blk.type = llm::ContentBlock::Type::File;
  file_blk.image_hash = "att-file-02";
  file_blk.image_media_type = "text/plain";
  file_blk.file_name = "trace.log";
  file_blk.file_bytes = 4096;
  mm.content.push_back(file_blk);

  (void)inbox.enqueueWithEvent(mm, agent::InboxQueueKind::NextTurn, 1000);
  CHECK(inbox.nextTurnSize() == 1 && inbox.nextStepSize() == 0);

  auto splices = inbox.steerById(mm.id, 1010);
  CHECK(splices.size() == 2);
  CHECK(splices[0].type == "agent/inbox/spliced" && splices[0].data.value("target", "") == "next-turn" &&
        splices[0].data.value("removedCount", 0) == 1 && splices[0].data.value("outcome", "") == "canceled");
  CHECK(splices[1].type == "agent/inbox/spliced" && splices[1].data.value("target", "") == "next-step" &&
        splices[1].data.value("removedCount", 0) == 0 && splices[1].data["inserted"].size() == 1);
  CHECK(inbox.nextTurnSize() == 0 && inbox.nextStepSize() == 1);
  CHECK(inbox.nextStepQueue().front().id == mm.id);
  CHECK(inbox.nextStepQueue().front().source.value("kind", "") == "steering");
  CHECK(inbox.nextStepQueue().front().content.size() == 3);
  // 重复迁移同一 id 返回空（幂等防重发）
  CHECK(inbox.steerById(mm.id, 1020).empty());
  CHECK(inbox.steerById("msg-nonexistent", 1021).empty());

  // 2) AgentLoop::steerQueuedMessage + pendingInboxSnapshot + 步间插话消费闭环
  TempDir tmp;
  auto store = std::make_shared<compat::SessionStore>(tmp.path / "sessions");
  auto att = std::make_shared<compat::AttachmentStore>(tmp.path);
  auto bus = std::make_shared<EventBus>();
  auto creds = std::make_shared<compat::CredentialStore>(tmp.path);
  auto registry = std::make_shared<llm::ProviderRegistry>(net::createDefaultHttpTransport(), creds);
  auto mock = std::make_shared<MockProvider>();

  bool step2_saw_steered_prompt = false;
  mock->steps.push_back([](const llm::GenerateRequest&, const llm::ChunkCallback& cb, std::stop_token) {
    cb({llm::StreamChunk::Kind::ToolCallStart, 100, 0, "", "tc-steer-1", "echo", std::nullopt, ""});
    cb({llm::StreamChunk::Kind::ToolCallDelta, 110, 0, R"({"msg":"step1"})", "tc-steer-1", "echo", std::nullopt, ""});
    cb({llm::StreamChunk::Kind::FinishReason, 120, 0, "", "", "", std::nullopt, "tool_calls"});
    return Result<void>::success();
  });
  mock->steps.push_back([&](const llm::GenerateRequest& req, const llm::ChunkCallback& cb, std::stop_token) {
    for (const auto& m : req.messages) {
      if (m.role == llm::Message::Role::User && m.id.starts_with("msg-")) {
        for (const auto& b : m.content) {
          if (b.type == llm::ContentBlock::Type::Text && b.text == "Steered multimodal focus") {
            step2_saw_steered_prompt = true;
          }
        }
      }
    }
    cb({llm::StreamChunk::Kind::TextDelta, 200, 0, "Adjusted on steered focus.", "", "", std::nullopt, ""});
    cb({llm::StreamChunk::Kind::FinishReason, 210, 0, "", "", "", std::nullopt, "stop"});
    return Result<void>::success();
  });
  registry->registerProvider(mock);

  auto tools = std::make_shared<agent::ToolRegistry>();
  tools->registerTool(std::make_shared<EchoTool>("echo", false));

  compat::SessionHeader hdr;
  hdr.id = "steer-atomic-sess";
  hdr.created_at_ms = 3000;
  hdr.cwd = utf::wideToUtf8(tmp.path.wstring());
  auto wh = store->createSession(hdr);
  CHECK(wh.ok());

  agent::AgentOptions opts;
  opts.selection = {"mock", "mock-1", "off", 16384, std::nullopt};
  opts.workspace_root = *hdr.cwd;
  agent::AgentLoop loop(std::move(wh.value()), {}, registry, tools, att, bus, opts);

  (void)loop.enqueueMessage("Turn 1 initial prompt", agent::InboxTarget::NextTurn);
  const std::string q_mm =
      loop.enqueueMessage("Steered multimodal focus", agent::InboxTarget::NextTurn, {img_blk, file_blk});

  auto snap_before = loop.pendingInboxSnapshot();
  CHECK(snap_before.size() == 2);
  CHECK(!snap_before[1].steering && snap_before[1].has_non_text && snap_before[1].attachments.size() == 2);
  CHECK(snap_before[1].attachments[0].is_image && snap_before[1].attachments[0].name == "arch.png" &&
        snap_before[1].attachments[0].bytes == 2048);
  CHECK(!snap_before[1].attachments[1].is_image && snap_before[1].attachments[1].name == "trace.log" &&
        snap_before[1].attachments[1].bytes == 4096);

  auto steer_res1 = loop.steerQueuedMessage(q_mm);
  CHECK(steer_res1.ok() && steer_res1.value());
  auto steer_res2 = loop.steerQueuedMessage(q_mm);
  CHECK(steer_res2.ok() && !steer_res2.value());

  auto snap_after = loop.pendingInboxSnapshot();
  CHECK(snap_after.size() == 2);
  // pendingInboxSnapshot 按优先队列顺序先输出 next-step（插话），再输出 next-turn（排队）
  CHECK(snap_after[0].steering && snap_after[0].id == q_mm &&
        snap_after[0].has_non_text && snap_after[0].attachments.size() == 2);
  CHECK(!snap_after[1].steering);

  CHECK(loop.runPendingTurns().ok());
  CHECK(step2_saw_steered_prompt);
  CHECK(loop.pendingInboxSnapshot().empty());

  const auto evs = loop.eventsSnapshot();
  bool found_steered_user_msg = false;
  for (const auto& ev : evs) {
    if (ev.type == "user/message" && ev.data.value("id", "") == q_mm) {
      found_steered_user_msg = (ev.data.contains("source") && ev.data["source"].value("kind", "") == "steering");
    }
  }
  CHECK(found_steered_user_msg);
  CHECK(agent::validateV4Lifecycle(evs).ok());
}

void testCompactionConfigGates() {
  // 实际 AgentLoop 门控：auto=false 或配置 invalid 时，压力/溢出/模型窗口收缩均不自动压缩；手动 /compact 仍可用。
  auto isSummaryReq = [](const dsh::llm::GenerateRequest& req) {
    for (const auto& m : req.messages) {
      for (const auto& b : m.content) {
        if (b.text.find("CONTEXT CHECKPOINT COMPACTION") != std::string::npos) return true;
      }
    }
    return false;
  };
  int requests = 0;
  int summary_requests = 0;
  auto countRequest = [&](const dsh::llm::GenerateRequest& req) {
    ++requests;
    if (isSummaryReq(req)) ++summary_requests;
  };
  struct Fixture {
    TempDir tmp;
    std::shared_ptr<dsh::compat::SessionStore> store;
    std::shared_ptr<dsh::compat::AttachmentStore> att;
    std::shared_ptr<dsh::EventBus> bus;
    std::shared_ptr<dsh::compat::CredentialStore> creds;
    std::shared_ptr<MockProvider> mock;
    std::shared_ptr<dsh::llm::ProviderRegistry> registry;
    std::shared_ptr<dsh::agent::ToolRegistry> tools;
    Fixture() {
      store = std::make_shared<dsh::compat::SessionStore>(tmp.path / "sessions");
      att = std::make_shared<dsh::compat::AttachmentStore>(tmp.path);
      bus = std::make_shared<dsh::EventBus>();
      creds = std::make_shared<dsh::compat::CredentialStore>(tmp.path);
      mock = std::make_shared<MockProvider>();
      registry = std::make_shared<dsh::llm::ProviderRegistry>(dsh::net::createDefaultHttpTransport(), creds);
      registry->registerProvider(mock);
      tools = std::make_shared<dsh::agent::ToolRegistry>();
    }
    std::unique_ptr<dsh::agent::AgentLoop> makeLoop(const std::string& id, bool auto_on, bool valid, int64_t trigger) {
      dsh::compat::SessionHeader hdr;
      hdr.id = id;
      hdr.created_at_ms = 1000;
      hdr.cwd = dsh::utf::wideToUtf8(tmp.path.wstring());
      auto wh = store->createSession(hdr);
      CHECK(wh.ok());
      dsh::agent::AgentOptions opts;
      opts.selection = {"mock", "mock-1", "off", 2048, std::nullopt};
      opts.workspace_root = *hdr.cwd;
      opts.context_gov.auto_compact_trigger_tokens = trigger;
      dsh::compat::CompactionBasicConfig raw;
      raw.auto_enabled = auto_on;
      dsh::agent::applyCompactionBasicConfig(opts.context_gov, raw, valid,
                                             valid ? "" : "invalid compaction config for test");
      return std::make_unique<dsh::agent::AgentLoop>(
          std::move(wh.value()), std::vector<dsh::compat::SessionEvent>{}, registry, tools, att, bus, opts);
    }
  };
  auto normalStep = [&](const std::string& text) -> MockProvider::StepFn {
    return [&, text](const dsh::llm::GenerateRequest& req, const dsh::llm::ChunkCallback& cb,
                     std::stop_token) -> dsh::Result<void> {
      countRequest(req);
      cb({dsh::llm::StreamChunk::Kind::TextDelta, 1, 0, text, "", "", std::nullopt, ""});
      cb({dsh::llm::StreamChunk::Kind::FinishReason, 2, 0, "", "", "", std::nullopt, "stop"});
      return dsh::Result<void>::success();
    };
  };
  auto failureStep = [&]() -> MockProvider::StepFn {
    return [&](const dsh::llm::GenerateRequest& req, const dsh::llm::ChunkCallback&,
               std::stop_token) -> dsh::Result<void> {
      countRequest(req);
      return dsh::Error::make(dsh::ErrorDomain::Llm, "SUMMARY_FAILED",
                              "simulated single summarizer failure", false);
    };
  };
  auto overflowStep = [&]() -> MockProvider::StepFn {
    return [&](const dsh::llm::GenerateRequest& req, const dsh::llm::ChunkCallback&,
               std::stop_token) -> dsh::Result<void> {
      countRequest(req);
      return dsh::Error::make(dsh::ErrorDomain::Llm, "CONTEXT_LENGTH_EXCEEDED",
                              "maximum context length exceeded", false);
    };
  };

  // auto=false：既有历史已超过 native trigger，自动压力不触发；手动 LLM /compact 仍执行一次摘要。
  {
    Fixture fx;
    requests = 0; summary_requests = 0;
    fx.mock->steps.push_back(normalStep("first answer without auto compaction"));
    fx.mock->steps.push_back(normalStep("second answer without auto compaction"));
    auto loop = fx.makeLoop("gate-auto-off-pressure", false, true, 10);
    loop->enqueueMessage("First prompt for the pressure gate");
    CHECK(loop->runPendingTurns().ok());
    loop->enqueueMessage("Second prompt above the threshold");
    CHECK(loop->runPendingTurns().ok());
    CHECK(requests == 2 && summary_requests == 0);
    fx.mock->steps.push_back(normalStep("manual checkpoint summary"));
    auto manual = loop->compactHistory();
    CHECK(manual.ok());
    CHECK(summary_requests == 1 && requests == 3);
    bool saw_manual_summary = false;
    for (const auto& ev : loop->eventsSnapshot()) {
      if (ev.type == "compaction/summary") { saw_manual_summary = true; break; }
    }
    CHECK(saw_manual_summary);
  }

  // 配置 invalid（即使 raw auto=true）：实际压力自动压缩不触发。
  {
    Fixture fx;
    requests = 0; summary_requests = 0;
    fx.mock->steps.push_back(normalStep("invalid config first answer"));
    fx.mock->steps.push_back(normalStep("invalid config second answer"));
    auto loop = fx.makeLoop("gate-invalid-pressure", true, false, 10);
    loop->enqueueMessage("First prompt with invalid compaction config");
    CHECK(loop->runPendingTurns().ok());
    loop->enqueueMessage("Second prompt with invalid compaction config");
    CHECK(loop->runPendingTurns().ok());
    CHECK(requests == 2 && summary_requests == 0);
  }

  // auto=false / invalid：实际 CONTEXT_LENGTH_EXCEEDED 不走自动摘要重试，只发出 1 次普通请求。
  auto checkOverflowGate = [&](const std::string& id, bool auto_on, bool valid) {
    Fixture fx;
    requests = 0; summary_requests = 0;
    fx.mock->steps.push_back(overflowStep());
    auto loop = fx.makeLoop(id, auto_on, valid, 0);
    loop->enqueueMessage("Trigger a context overflow error");
    (void)loop->runPendingTurns();
    CHECK(requests == 1 && summary_requests == 0);
  };
  checkOverflowGate("gate-auto-off-overflow", false, true);
  checkOverflowGate("gate-invalid-overflow", true, false);

  // auto=false：切到更小上下文窗口模型时不做模型切换前自动压缩，切换后的普通请求正常完成。
  {
    Fixture fx;
    requests = 0; summary_requests = 0;
    auto prev_md = fx.registry->findModelDefinition("mock", "mock-1");
    auto next_md = fx.registry->findModelDefinition("mock", "mock-small");
    CHECK(prev_md.has_value() && next_md.has_value() && prev_md->context_window > next_md->context_window);
    fx.mock->steps.push_back(normalStep("first model answer before switch"));
    auto loop = fx.makeLoop("gate-auto-off-model-switch", false, true, 10);
    loop->enqueueMessage("Seed history before changing model");
    CHECK(loop->runPendingTurns().ok());
    loop->setModelSelection({"mock", "mock-small", "off", 2048, std::nullopt});
    fx.mock->steps.push_back(normalStep("small model answer after switch"));
    loop->enqueueMessage("Switch to the smaller context window");
    CHECK(loop->runPendingTurns().ok());
    CHECK(requests == 2 && summary_requests == 0);
    CHECK(loop->status() == dsh::agent::AgentStatus::Idle);
  }

  // 退役 compaction_retries：一次自动摘要失败后不重试，直接由后续普通请求完成本轮。
  {
    Fixture fx;
    requests = 0; summary_requests = 0;
    fx.mock->steps.push_back(normalStep("first answer before failed summary"));
    auto loop = fx.makeLoop("gate-single-summary-failure", true, true, 10);
    loop->enqueueMessage("Seed history for one-shot summary failure");
    CHECK(loop->runPendingTurns().ok());
    fx.mock->steps.push_back(failureStep());
    fx.mock->steps.push_back(normalStep("normal answer after failed summary"));
    loop->enqueueMessage("Second prompt triggers one failed summary");
    CHECK(loop->runPendingTurns().ok());
    CHECK(requests == 3 && summary_requests == 1);
  }
}

}  // namespace

int main() {
  testMultiStepToolLoopAndPlanMode();
  testLruSessionManager();
  testProviderSerialization();
  testSurfacePositionalReplaceAndV4Repair();
  testPhase2LoopMeterPromptAndCompaction();
  testCompactionConfigGates();
  testFeedbackPersistenceAndAutoApprovalPolicy();
  testPruneIdempotencyAndStrictSnapshotIntegrity();
  testInboxAtomicSteerAndMultimodalSnapshot();

  if (g_failures == 0) {
    std::cout << "[PASS] All M2 dsh_llm & dsh_agent tests passed!\n";
    return 0;
  }
  std::cerr << "[FAIL] " << g_failures << " assertion(s) failed.\n";
  return 1;
}
