#include "base/crypto.h"
#include "base/event_bus.h"
#include "base/thread_pool.h"
#include "base/utf.h"
#include "compat/attachments.h"
#include "compat/session_store.h"
#include "llm/provider.h"
#include "plugin/services/action_cards_service.h"
#include "proto/rpc/acp_codec.h"
#include "proto/rpc/jsonrpc_peer.h"
#include "proto/rpc/sdk_server.h"
#include "proto/rpc/stdio_frame_channel.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <filesystem>
#include <future>
#include <iostream>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace {

int g_failures = 0;

#define CHECK(expr)                                                                         \
  do {                                                                                      \
    if (!(expr)) {                                                                          \
      std::cerr << "[FAIL] " << __FILE__ << ":" << __LINE__ << " -> " << #expr << '\n';     \
      ++g_failures;                                                                         \
    }                                                                                       \
  } while (0)

struct ScopedTempDir {
  std::filesystem::path dir;
  ScopedTempDir() {
    dir = std::filesystem::temp_directory_path() /
          ("dsh-rpc-cards-test-" + dsh::crypto::randomUuidV4());
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
  }
  ~ScopedTempDir() {
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
  }
};

// 最小合法 1x1 透明 PNG 字节序列（用于验证多模态图像附件嗅探与存储）
std::vector<uint8_t> makeTinyValidPng() {
  static constexpr uint8_t kPng[] = {
      0x89, 0x50, 0x4E, 0x47, 0x0D, 0x0A, 0x1A, 0x0A, 0x00, 0x00, 0x00, 0x0D,
      0x49, 0x48, 0x44, 0x52, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x01,
      0x08, 0x06, 0x00, 0x00, 0x00, 0x1F, 0x15, 0xC4, 0x89, 0x00, 0x00, 0x00,
      0x0A, 0x49, 0x44, 0x41, 0x54, 0x78, 0x9C, 0x63, 0x00, 0x01, 0x00, 0x00,
      0x05, 0x00, 0x01, 0x0D, 0x0A, 0x2D, 0xB4, 0x00, 0x00, 0x00, 0x00, 0x49,
      0x45, 0x4E, 0x44, 0xAE, 0x42, 0x60, 0x82,
  };
  return std::vector<uint8_t>(std::begin(kPng), std::end(kPng));
}

// 内存单向字节队列：用于构建零进程依赖的全双工 JSON-RPC 管道
struct MemoryByteQueue {
  std::mutex mu;
  std::condition_variable cv;
  std::deque<std::string> chunks;
  bool closed = false;

  bool write(std::string_view data) {
    {
      std::scoped_lock lk(mu);
      if (closed) return false;
      chunks.emplace_back(data);
    }
    cv.notify_one();
    return true;
  }

  std::string read() {
    std::unique_lock lk(mu);
    cv.wait(lk, [&]() { return closed || !chunks.empty(); });
    if (chunks.empty()) return {};
    std::string out = std::move(chunks.front());
    chunks.pop_front();
    return out;
  }

  void close() {
    {
      std::scoped_lock lk(mu);
      closed = true;
    }
    cv.notify_all();
  }
};

// 1. StdioFrameChannel 混合帧切分（2 字节碎片流、Content-Length 自适应回写与 64MiB 超界阻断）
void testStdioFrameChannelMixedFramingAndBounds() {
  const std::string body1 = R"({"jsonrpc":"2.0","id":1,"text":"你好🚀"})";
  const std::string raw_stream =
      "\r\nContent-Length: " + std::to_string(body1.size()) + "\r\nX-Trace: 42\r\n\r\n" + body1 +
      R"({"jsonrpc":"2.0","id":2,"ok":true})" + "\r\n" +
      "content-length: 17\n\n{\"hello\":\"world\"}\n" +
      R"({"tail":99})";

  size_t cursor = 0;
  std::string captured_out;
  dsh::proto::rpc::StdioFrameChannel ch(
      [&]() -> std::string {
        if (cursor >= raw_stream.size()) return {};
        const size_t n = std::min<size_t>(2, raw_stream.size() - cursor);
        std::string piece = raw_stream.substr(cursor, n);
        cursor += n;
        return piece;
      },
      [&](std::string_view out) {
        captured_out.append(out);
        return true;
      });

  auto f1 = ch.readFrame();
  auto f2 = ch.readFrame();
  auto f3 = ch.readFrame();
  auto f4 = ch.readFrame();
  auto f5 = ch.readFrame();

  CHECK(f1.has_value() && *f1 == body1);
  CHECK(f2.has_value() && *f2 == R"({"jsonrpc":"2.0","id":2,"ok":true})");
  CHECK(f3.has_value() && *f3 == R"({"hello":"world"})");
  CHECK(f4.has_value() && *f4 == R"({"tail":99})");
  CHECK(!f5.has_value());

  // 观测到入站 Content-Length 头后，出站自动切换为标准 Content-Length 帧头封装
  CHECK(ch.writeFrame(R"({"ack":true})").ok());
  CHECK(captured_out == "Content-Length: 12\r\n\r\n{\"ack\":true}");

  // 验证超过 64 MiB 上限的畸形 Content-Length 立即熔断关闭通道
  bool fed_once = false;
  dsh::proto::rpc::StdioFrameChannel bomb_ch(
      [&]() -> std::string {
        if (fed_once) return {};
        fed_once = true;
        return "Content-Length: 99999999\r\n\r\n{}";
      },
      [](std::string_view) { return true; });
  CHECK(!bomb_ch.readFrame().has_value());
  CHECK(bomb_ch.isClosed());
}

// 2. JsonRpcPeer 全双工反向重入请求（审批回调不死锁）与 $/cancelRequest 即时取消测试
void testJsonRpcPeerDuplexCallbackAndCancel() {
  dsh::ThreadPool pool(4);
  auto c2s = std::make_shared<MemoryByteQueue>();
  auto s2c = std::make_shared<MemoryByteQueue>();

  auto client_chan = std::make_shared<dsh::proto::rpc::StdioFrameChannel>(
      [s2c]() { return s2c->read(); },
      [c2s](std::string_view s) { return c2s->write(s); },
      [s2c, c2s]() { s2c->close(); c2s->close(); });
  auto server_chan = std::make_shared<dsh::proto::rpc::StdioFrameChannel>(
      [c2s]() { return c2s->read(); },
      [s2c](std::string_view s) { return s2c->write(s); },
      [c2s, s2c]() { c2s->close(); s2c->close(); });

  dsh::proto::rpc::JsonRpcPeer client_peer(client_chan, pool);
  dsh::proto::rpc::JsonRpcPeer server_peer(server_chan, pool);

  // 客户端注册反向审批处理器：模拟服务端在执行请求中途反向请求客户端审批
  client_peer.setRequestHandler(
      [](std::string_view method, const nlohmann::json& params, std::stop_token) -> nlohmann::json {
        if (method == "approval/request") {
          return {{"outcome", "allowed-once"}, {"echoTool", params.value("toolName", "")}};
        }
        throw dsh::proto::rpc::JsonRpcErrorException::methodNotFound(std::string(method));
      });

  std::promise<void> slow_entered;
  auto slow_entered_fut = slow_entered.get_future();
  std::atomic<bool> slow_cancelled{false};

  server_peer.setRequestHandler(
      [&](std::string_view method, const nlohmann::json& params, std::stop_token stop) -> nlohmann::json {
        if (method == "run_guarded_tool") {
          auto rev = server_peer.callClient("approval/request", {{"toolName", params.value("tool", "")}}, stop);
          CHECK(rev.ok());
          return {{"approved", rev.ok() && rev->value("outcome", "") == "allowed-once"},
                  {"tool", rev.ok() ? rev->value("echoTool", "") : ""}};
        }
        if (method == "slow_op") {
          slow_entered.set_value();
          while (!stop.stop_requested()) {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
          }
          slow_cancelled.store(true, std::memory_order_release);
          throw dsh::proto::rpc::JsonRpcErrorException(-32800, "Request cancelled");
        }
        throw dsh::proto::rpc::JsonRpcErrorException::methodNotFound(std::string(method));
      });

  std::thread client_reader([&]() { client_peer.runReadLoop(); });
  std::thread server_reader([&]() { server_peer.runReadLoop(); });

  // 验证全双工重入调用无死锁完成
  auto guarded_res = client_peer.callClient("run_guarded_tool", {{"tool", "bash"}});
  CHECK(guarded_res.ok());
  if (guarded_res.ok()) {
    CHECK(guarded_res->value("approved", false));
    CHECK(guarded_res->value("tool", "") == "bash");
  }

  // 验证 $/cancelRequest 通知触发服务端入站请求 stop_token
  CHECK(c2s->write("{\"jsonrpc\":\"2.0\",\"id\":\"req-slow\",\"method\":\"slow_op\",\"params\":{}}\n"));
  CHECK(slow_entered_fut.wait_for(std::chrono::seconds(2)) == std::future_status::ready);
  CHECK(client_peer.notifyClient("$/cancelRequest", {{"id", "req-slow"}}).ok());

  for (int i = 0; i < 50 && !slow_cancelled.load(std::memory_order_acquire); ++i) {
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
  }
  CHECK(slow_cancelled.load(std::memory_order_acquire));

  client_peer.close();
  server_peer.close();
  client_reader.join();
  server_reader.join();
  pool.shutdown();
}

// 3. ACP 编解码器与 SDK 附件路径穿越防御测试
class DummyProvider final : public dsh::llm::ILlmProvider {
public:
  dsh::llm::ProviderInfo info() const override {
    return {"deepseek", "DeepSeek", "anthropic", {}, 128000};
  }
  dsh::Result<void> generateStream(
      const dsh::llm::GenerateRequest& req,
      const dsh::llm::ChunkCallback&,
      std::stop_token) override {
    if (req.on_attempt_started) req.on_attempt_started();
    return dsh::Error::make(dsh::ErrorDomain::Llm, "STUB", "stub");
  }
};

void testAcpCodecAndSdkAttachmentHexValidation() {
  using namespace dsh::proto::rpc;

  // 游标往返与防篡改校验
  const std::string cur = encodeAcpSessionCursor(1733112000123LL, "sess-001");
  auto dec = decodeAcpSessionCursor(cur);
  CHECK(dec.has_value() && dec->first == 1733112000123LL && dec->second == "sess-001");
  CHECK(!decodeAcpSessionCursor("invalid_cursor!").has_value());
  CHECK(!decodeAcpSessionCursor(cur + "=").has_value());

  // StopReason 精确映射（interrupted 映射为 cancelled，aborted 映射为 end_turn）
  CHECK(acpTurnEndToStopReason({{"kind", "completed"}}, false) == "end_turn");
  CHECK(acpTurnEndToStopReason({{"kind", "max-tokens"}}, false) == "max_tokens");
  CHECK(acpTurnEndToStopReason({{"kind", "interrupted"}}, false) == "cancelled");
  CHECK(acpTurnEndToStopReason({{"kind", "aborted"}}, false) == "end_turn");
  CHECK(acpTurnEndToStopReason({{"kind", "completed"}}, true) == "cancelled");

  // SessionEvent -> ACP session/update 增量转换
  dsh::compat::SessionEvent msg_ev;
  msg_ev.type = "assistant/message";
  msg_ev.data = {
      {"message", {
          {"id", "m1"},
          {"content", nlohmann::json::array({
              {{"type", "reasoning"}, {"text", "Let me check"}},
              {{"type", "text"}, {"text", "Done!"}},
          })},
      }},
      {"usage", {{"inputTokens", 120}, {"outputTokens", 30}}},
  };
  auto upds = buildAcpSessionUpdates(msg_ev, nullptr, 128000, 4096);
  CHECK(upds.size() == 3);
  if (upds.size() == 3) {
    CHECK(upds[0].value("sessionUpdate", "") == "agent_thought_chunk");
    CHECK(upds[1].value("sessionUpdate", "") == "agent_message_chunk");
    CHECK(upds[2].value("sessionUpdate", "") == "usage_update" && upds[2].value("used", 0) == 4096);
  }

  ScopedTempDir tmp;
  auto att_store = std::make_shared<dsh::compat::AttachmentStore>(tmp.dir / "attachments");
  const auto png_bytes = makeTinyValidPng();
  const std::string png_b64 = dsh::crypto::toBase64(png_bytes);

  std::string prompt_txt;
  std::vector<dsh::llm::ContentBlock> extra_blocks;
  parseAcpPromptBlocks(
      nlohmann::json::array({
          {{"type", "text"}, {"text", "Inspect this image"}},
          {{"type", "image"}, {"mimeType", "image/png"}, {"data", png_b64}},
      }),
      true, att_store.get(), prompt_txt, extra_blocks);
  CHECK(prompt_txt == "Inspect this image");
  CHECK(extra_blocks.size() == 1 && extra_blocks[0].image_hash.starts_with("sha256:") &&
        extra_blocks[0].image_hash.size() == 71);

  // 声明 MIME 与真实字节头不符时必须抛出 -32602 InvalidParams
  bool mime_mismatch_caught = false;
  try {
    parseAcpPromptBlocks(
        nlohmann::json::array({{{"type", "image"}, {"mimeType", "image/jpeg"}, {"data", png_b64}}}),
        true, att_store.get(), prompt_txt, extra_blocks);
  } catch (const JsonRpcErrorException& ex) {
    mime_mismatch_caught = (ex.code() == -32602);
  }
  CHECK(mime_mismatch_caught);

  // 验证 HarnessSdkServer 拒绝 64 字符长但含路径穿越字符的伪造 attachment.id
  dsh::ThreadPool pool(2);
  auto ch = std::make_shared<StdioFrameChannel>([](std::string_view) { return true; });
  JsonRpcPeer dummy_peer(ch, pool);
  auto providers = std::make_shared<dsh::llm::ProviderRegistry>(nullptr, nullptr);
  providers->registerProvider(std::make_shared<DummyProvider>(), true);

  SdkServerDeps deps;
  deps.dsh_home = tmp.dir;
  deps.attachment_store = att_store;
  deps.providers = providers;
  deps.default_provider = "deepseek";
  deps.default_model = "deepseek-chat";

  HarnessSdkServer sdk(std::move(deps), dummy_peer);
  auto init_resp = sdk.handleRequest(
      "initialize",
      {{"cwd", dsh::utf::wideToUtf8(tmp.dir.wstring())},
       {"provider", "deepseek"},
       {"model", "deepseek-chat"}},
      {});
  CHECK(init_resp.contains("serverInfo"));

  // 64 字节长但含 "../" 的攻击载荷必须被拦截为 -32602
  const std::string evil_64 = "../../../../etc/passwd000000000000000000000000000000000000000000";
  CHECK(evil_64.size() == 64);
  bool traversal_blocked = false;
  try {
    (void)sdk.handleRequest(
        "session/prompt",
        {{"sessionId", "s1"},
         {"contentBlocks", nlohmann::json::array({
             {{"type", "image"}, {"attachment", {{"id", evil_64}, {"mediaType", "image/png"}}}},
         })}},
        {});
  } catch (const JsonRpcErrorException& ex) {
    traversal_blocked = (ex.code() == -32602);
  }
  CHECK(traversal_blocked);

  sdk.shutdown();
  dummy_peer.close();
  pool.shutdown();
}

// 4. ActionCards 大小写无关围栏解析、流式尾部防闪烁与异常 JSON 原文保留测试
void testActionCardFenceExtractionAndService() {
  using namespace dsh::plugin;

  const std::string md =
      "Here is a plugin suggestion:\n\n"
      "```ACTION-CARD\n"
      "{\"action\":\"enable_official_plugin\",\"title\":\"Git Forge\",\"brief\":\"View PR checks\",\"details\":{\"pluginId\":\"forge\"}}\n"
      "```\n\n"
      "And normal code:\n"
      "```json\n"
      "{\"keep\":true}\n"
      "```\n";

  auto res = extractActionCardFences(md, "msg-10", false);
  CHECK(res.proposals.size() == 1);
  if (!res.proposals.empty()) {
    CHECK(res.proposals[0].card_id == "msg-10");
    CHECK(res.proposals[0].action == "enable_official_plugin");
    CHECK(res.proposals[0].title == "Git Forge");
  }
  CHECK(res.cleaned_markdown.find("ACTION-CARD") == std::string::npos);
  CHECK(res.cleaned_markdown.find("{\"keep\":true}") != std::string::npos);

  // 流式输出半截 ```act 或未闭合 action-card 时自动隐藏尾部，避免 UI 裸露栅栏闪烁
  auto stream_partial_hdr = extractActionCardFences("Hello world\n```action", "msg-11", true);
  CHECK(stream_partial_hdr.cleaned_markdown == "Hello world");
  CHECK(stream_partial_hdr.proposals.empty());

  auto stream_unclosed_body = extractActionCardFences(
      "Intro text\n```action-card\n{\"action\":\"enable_official_plugin\"", "msg-12", true);
  CHECK(stream_unclosed_body.cleaned_markdown == "Intro text");
  CHECK(stream_unclosed_body.proposals.empty());

  // 非流式终态下若围栏内 JSON 损坏，保留原始围栏文本而不静默吞字
  const std::string broken_md = "Note:\n```action-card\n{not valid json}\n```";
  auto broken_res = extractActionCardFences(broken_md, "msg-13", false);
  CHECK(broken_res.proposals.empty());
  CHECK(broken_res.cleaned_markdown.find("{not valid json}") != std::string::npos);

  // ActionCardsService 决策记录与单次模型提醒消费
  ActionCardsService svc(true);
  svc.recordDecision("sess-1", {"msg-10", "enable_official_plugin", "enabled", {{"pluginId", "forge"}}}, true);
  auto found = svc.findDecision("sess-1", "msg-10");
  CHECK(found.has_value() && found->phase == "enabled");

  auto notice1 = svc.consumePendingModelStatusNotice("sess-1");
  CHECK(notice1.has_value() && notice1->text.find("msg-10") != std::string::npos);
  CHECK(!svc.consumePendingModelStatusNotice("sess-1").has_value());
}

void testSdkSessionResumeQueueRpc() {
  using namespace dsh::proto::rpc;

  ScopedTempDir tmp;
  const std::string cwd_utf8 = dsh::utf::wideToUtf8(tmp.dir.wstring());
  auto store = std::make_shared<dsh::compat::SessionStore>(tmp.dir / "sessions");
  auto att_store = std::make_shared<dsh::compat::AttachmentStore>(tmp.dir / "attachments");
  auto bus = std::make_shared<dsh::EventBus>();
  auto providers = std::make_shared<dsh::llm::ProviderRegistry>(nullptr, nullptr);
  providers->registerProvider(std::make_shared<DummyProvider>(), true);
  auto tools = std::make_shared<dsh::agent::ToolRegistry>();
  auto mgr = std::make_shared<dsh::agent::SessionManager>(store, providers, tools, att_store, bus, 8);

  dsh::ThreadPool pool(2);
  auto ch = std::make_shared<StdioFrameChannel>([](std::string_view) { return true; });
  JsonRpcPeer dummy_peer(ch, pool);

  SdkServerDeps deps;
  deps.dsh_home = tmp.dir;
  deps.session_store = store;
  deps.attachment_store = att_store;
  deps.providers = providers;
  deps.session_mgr = mgr;
  deps.default_provider = "deepseek";
  deps.default_model = "deepseek-chat";
  deps.turn_pool = &pool;

  HarnessSdkServer sdk(std::move(deps), dummy_peer);
  (void)sdk.handleRequest(
      "initialize",
      {{"cwd", cwd_utf8}, {"provider", "deepseek"}, {"model", "deepseek-chat"}},
      {});

  auto make_agent_opts = [&]() {
    dsh::agent::AgentOptions opts;
    opts.selection = {"deepseek", "deepseek-chat", "off", 1024, std::nullopt};
    opts.workspace_root = cwd_utf8;
    opts.preset = "standard";
    return opts;
  };
  auto make_header = [&](const std::string& id) {
    dsh::compat::SessionHeader hdr;
    hdr.id = id;
    hdr.created_at_ms = 1700000000000;
    hdr.cwd = cwd_utf8;
    return hdr;
  };

  // 参数校验：缺 sessionId / 空 sessionId / 未知字段均为 -32602
  int invalid_param_cases = 0;
  const nlohmann::json bad_params[] = {
      nlohmann::json::object(),
      nlohmann::json{{"sessionId", ""}},
      nlohmann::json{{"sessionId", 42}},
      nlohmann::json{{"sessionId", "x", "extra", true}},
  };
  for (const auto& bp : bad_params) {
    try {
      (void)sdk.handleRequest("session/resumeQueue", bp, {});
    } catch (const JsonRpcErrorException& ex) {
      if (ex.code() == -32602) ++invalid_param_cases;
    }
  }
  CHECK(invalid_param_cases == 4);

  // 不存在的会话返回 data.code="session/not-found"，且绝不隐式创建新会话
  bool not_found_ok = false;
  try {
    (void)sdk.handleRequest("session/resumeQueue", {{"sessionId", "missing-rq-session"}}, {});
  } catch (const JsonRpcErrorException& ex) {
    not_found_ok = ex.code() == -32002 && ex.data().is_object() &&
                   ex.data().value("code", "") == "session/not-found";
  }
  CHECK(not_found_ok);
  CHECK(mgr->findLiveSession("missing-rq-session") == nullptr);
  CHECK(!store->findSessionById("missing-rq-session").has_value());

  // 在线普通会话（空 inbox）幂等返回 {accepted:true}，不报错
  auto ord = mgr->createAndAttach(make_header("rq-ordinary"), make_agent_opts());
  CHECK(ord.ok());
  const auto rq_empty = sdk.handleRequest("session/resumeQueue", {{"sessionId", "rq-ordinary"}}, {});
  const auto rq_empty_again = sdk.handleRequest("session/resumeQueue", {{"sessionId", "rq-ordinary"}}, {});
  CHECK(rq_empty.value("accepted", false) && rq_empty_again.value("accepted", false));

  // 普通会话有 pending 队列时恢复消费并幂等接受；DummyProvider 立即返回错误使后台轮次迅速收尾
  auto ord_loop = mgr->findLiveSession("rq-ordinary");
  CHECK(ord_loop != nullptr);
  if (ord_loop) {
    ord_loop->enqueueMessage("queued while stopped");
    const auto rq_pending = sdk.handleRequest("session/resumeQueue", {{"sessionId", "rq-ordinary"}}, {});
    CHECK(rq_pending.value("accepted", false));
  }

  // 普通父会话 + one-shot / continuable 子会话的所有权 fence
  auto parent = mgr->createAndAttach(make_header("rq-parent"), make_agent_opts());
  CHECK(parent.ok());
  auto parent_loop = parent.ok() ? parent.value() : nullptr;

  auto one_hdr = make_header("rq-one-shot");
  one_hdr.origin = "subagent";
  one_hdr.delegation_depth = 1;
  one_hdr.parent_session = "rq-parent";
  auto one_child = mgr->createAndAttach(one_hdr, make_agent_opts());
  CHECK(one_child.ok());
  if (parent_loop) {
    CHECK(parent_loop->appendDomainEvent("subagent/spawn",
                                         {{"childSessionId", "rq-one-shot"}, {"mode", "one-shot"}}).ok());
  }
  bool one_shot_blocked = false;
  try {
    (void)sdk.handleRequest("session/resumeQueue", {{"sessionId", "rq-one-shot"}}, {});
  } catch (const JsonRpcErrorException& ex) {
    one_shot_blocked = ex.code() == -32002 && ex.data().value("code", "") == "session/agent-busy";
  }
  CHECK(one_shot_blocked);

  auto cont_hdr = make_header("rq-cont-child");
  cont_hdr.origin = "subagent";
  cont_hdr.delegation_depth = 1;
  cont_hdr.parent_session = "rq-parent";
  auto cont_child = mgr->createAndAttach(cont_hdr, make_agent_opts());
  CHECK(cont_child.ok());
  if (parent_loop) {
    CHECK(parent_loop->appendDomainEvent("subagent/spawn",
                                         {{"childSessionId", "rq-cont-child"}, {"mode", "continuable"}}).ok());
  }
  const auto rq_cont = sdk.handleRequest("session/resumeQueue", {{"sessionId", "rq-cont-child"}}, {});
  CHECK(rq_cont.value("accepted", false));

  // 冷子会话（另一 SessionManager 只从磁盘读 header、不持有 live loop）同样拒绝为 session/agent-busy
  auto cold_mgr = std::make_shared<dsh::agent::SessionManager>(store, providers, tools, att_store, bus, 8);
  auto cold_deps = SdkServerDeps{};
  cold_deps.dsh_home = tmp.dir;
  cold_deps.session_store = store;
  cold_deps.attachment_store = att_store;
  cold_deps.providers = providers;
  cold_deps.session_mgr = cold_mgr;
  cold_deps.default_provider = "deepseek";
  cold_deps.default_model = "deepseek-chat";
  cold_deps.turn_pool = &pool;
  HarnessSdkServer cold_sdk(std::move(cold_deps), dummy_peer);
  (void)cold_sdk.handleRequest(
      "initialize",
      {{"cwd", cwd_utf8}, {"provider", "deepseek"}, {"model", "deepseek-chat"}},
      {});
  bool cold_sub_blocked = false;
  try {
    (void)cold_sdk.handleRequest("session/resumeQueue", {{"sessionId", "rq-cont-child"}}, {});
  } catch (const JsonRpcErrorException& ex) {
    cold_sub_blocked = ex.code() == -32002 && ex.data().value("code", "") == "session/agent-busy";
  }
  CHECK(cold_sub_blocked);
  cold_sdk.shutdown();

  sdk.shutdown();
  dummy_peer.close();
  pool.shutdown();
}

}  // namespace

int main() {
  testStdioFrameChannelMixedFramingAndBounds();
  testJsonRpcPeerDuplexCallbackAndCancel();
  testAcpCodecAndSdkAttachmentHexValidation();
  testActionCardFenceExtractionAndService();
  testSdkSessionResumeQueueRpc();

  if (g_failures == 0) {
    std::cout << "[PASS] All RPC protocol & action cards tests passed!\n";
    return 0;
  }
  std::cerr << "[FAIL] " << g_failures << " assertion(s) failed.\n";
  return 1;
}
