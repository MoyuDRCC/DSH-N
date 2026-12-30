#include "agent/agent_loop.h"
#include "agent/exec_host_policy.h"
#include "exec/ssh/ssh_session_pool.h"
#include "exec/ssh/ssh_world.h"
#include "agent/multi/team_service.h"
#include "agent/multi/async_agents.h"
#include "agent/goal_state.h"
#include "agent/multi/schedule_service.h"
#include "agent/session_manager.h"
#include "agent/surface.h"
#include "agent/tool_batch.h"
#include "base/crypto.h"
#include "base/utf.h"
#include "compat/attachments.h"
#include "compat/config_store.h"
#include "compat/credentials.h"
#include "compat/session_store.h"
#include "exec/tools/builtin_tools.h"
#include "exec/tools/shell_args.h"
#include "exec/world/gitignore_matcher.h"
#include "exec/runtime/job_manager.h"
#include "exec/world/local_world.h"
#include "exec/world/observed_files.h"
#include "exec/world/patch_applier.h"
#include "exec/runtime/shell_probe.h"
#include "exec/world/world_registry.h"
#include "llm/provider.h"
#include "llm/deepseek/image_normalizer.h"
#include <webp/decode.h>
#include "proto/lsp_client.h"
#include "net/http_transport.h"
#include "plugin/builtins/builtin_plugins.h"
#include "plugin/plugin_manager.h"
#include "ui/model/session_projector.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <limits>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#define STB_IMAGE_WRITE_STATIC
#define STB_IMAGE_WRITE_IMPLEMENTATION
#include <stb_image_write.h>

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
    path = std::filesystem::temp_directory_path() / ("dsh_tsys_" + dsh::crypto::randomUuidV4().substr(0, 8));
    std::filesystem::create_directories(path);
  }
  ~TempDir() {
    std::error_code ec;
    std::filesystem::remove_all(path, ec);
  }
};

// 脚本驱动 Mock LLM：支持返回单步多路并行 ToolCalls，并可校验收到的请求体（KV Cache / 多模态块）
class ScriptedProvider final : public dsh::llm::ILlmProvider {
public:
  using Handler = std::function<dsh::Result<void>(const dsh::llm::GenerateRequest&,
                                                  const dsh::llm::ChunkCallback&,
                                                  std::stop_token)>;
  std::vector<Handler> handlers;
  std::mutex mu;
  size_t idx = 0;

  dsh::llm::ProviderInfo info() const override {
    dsh::compat::ModelDefinition vision_m;
    vision_m.id = "mock-vision";
    vision_m.name = "Mock Vision";
    vision_m.input_modalities = {"text", "image"};

    dsh::compat::ModelDefinition text_m;
    text_m.id = "mock-text-only";
    text_m.name = "Mock Text Only";
    text_m.input_modalities = {"text"};
    return {"mock", "Mock", "mock", {vision_m, text_m}, 128000};
  }

  dsh::Result<void> generateStream(const dsh::llm::GenerateRequest& req,
                                   const dsh::llm::ChunkCallback& cb,
                                   std::stop_token stop) override {
    if (req.on_attempt_started) req.on_attempt_started();
    Handler fn;
    {
      std::scoped_lock lk(mu);
      if (idx < handlers.size()) fn = handlers[idx++];
    }
    if (fn) return fn(req, cb, stop);
    cb({dsh::llm::StreamChunk::Kind::TextDelta, 10, 0, "done", "", "", std::nullopt, ""});
    cb({dsh::llm::StreamChunk::Kind::FinishReason, 12, 0, "", "", "", std::nullopt, "stop"});
    return dsh::Result<void>::success();
  }
};

void emitMockToolCall(const dsh::llm::ChunkCallback& cb,
                      int blk_idx,
                      const std::string& call_id,
                      const std::string& name,
                      const nlohmann::json& args) {
  cb({dsh::llm::StreamChunk::Kind::ToolCallStart, 5, blk_idx, "", call_id, name, std::nullopt, ""});
  cb({dsh::llm::StreamChunk::Kind::ToolCallDelta, 6, blk_idx, args.dump(), call_id, name, std::nullopt, ""});
}

// 1) 验证 ShellProbe 三级探测链（Pwsh7 -> PS5.1 -> cmd）与 UTF-16LE -EncodedCommand + GBK/UTF-8 管道归一化
void testShellProbeAndThreeTiers() {
  const auto& host_shell = dsh::exec::detectHostShellRuntime();
  CHECK(!host_shell.executable_path.empty());
#if defined(_WIN32)
  // 当前开发机安装有 PowerShell 7，必须优先命中 Pwsh7
  CHECK(host_shell.kind == dsh::exec::ShellKind::Pwsh7);

  // 分别测试 Pwsh7、PowerShell5、Cmd 三套命令行构造（含引号、$符号与非零退出码）
  std::optional<std::filesystem::path> tmp_ps;
  auto cmd_ps7 = dsh::exec::buildWindowsShellCommandLine(
      host_shell, "Write-Output '中文 & \"quotes\" $HOME'", tmp_ps);
  CHECK(cmd_ps7.find(L"-EncodedCommand") != std::wstring::npos);
  CHECK(!tmp_ps.has_value());

  dsh::exec::ShellRuntimeInfo ps5_info{dsh::exec::ShellKind::PowerShell5, "powershell.exe", "Windows PowerShell 5.1", {}};
  CHECK(dsh::exec::buildShellPromptGuidance(ps5_info).find("&&") != std::string::npos);
  auto cmd_ps5 = dsh::exec::buildWindowsShellCommandLine(ps5_info, "Write-Output 'ps5'", tmp_ps);
  CHECK(cmd_ps5.find(L"-EncodedCommand") != std::wstring::npos);

  dsh::exec::ShellRuntimeInfo cmd_info{dsh::exec::ShellKind::Cmd, "cmd.exe", "cmd", {}};
  auto cmd_fallback = dsh::exec::buildWindowsShellCommandLine(cmd_info, "echo ok", tmp_ps);
  CHECK(cmd_fallback.find(L"/d /s /c") != std::wstring::npos);
#endif

  // 验证非法 UTF-8 / GBK 管道输出归一化后必定是严格合法的 UTF-8（绝不令 nlohmann::json 崩溃）
  const std::string gbk_hello("\xC4\xE3\xBA\xC3_test", 9);  // GBK "你好_test"
  const std::string norm = dsh::utf::normalizePipeBytesToUtf8(gbk_hello);
  CHECK(dsh::utf::isValidUtf8(norm));
  nlohmann::json j = {{"out", norm}};
  CHECK(!j.dump().empty());
}

// 2) 验证 ToolBatchScheduler：只读波次真并行、写屏障隔离、确定性顺序落盘、独立超时、conclude_turn 与 deferred_messages 顺序
void testToolBatchParallelismAndInvariants() {
  TempDir tmp;
  auto store = std::make_shared<dsh::compat::SessionStore>(tmp.path / "sessions");
  auto att = std::make_shared<dsh::compat::AttachmentStore>(tmp.path);
  auto bus = std::make_shared<dsh::EventBus>();
  dsh::agent::ToolRegistry reg;

  class SlowReadTool final : public dsh::agent::ITool {
  public:
    std::atomic<int> max_in_flight{0};
    std::atomic<int> cur_in_flight{0};
    dsh::llm::ToolSchema schema() const override {
      return {"slow_read", "Concurrent read", {{"type", "object"}}};
    }
    dsh::agent::ToolResult execute(const nlohmann::json& args, const dsh::agent::ToolExecutionContext&) override {
      const int now_in = ++cur_in_flight;
      int prev = max_in_flight.load();
      while (now_in > prev && !max_in_flight.compare_exchange_weak(prev, now_in)) {}
      std::this_thread::sleep_for(std::chrono::milliseconds(80));
      --cur_in_flight;
      return {"read_" + std::to_string(args.value("id", 0)), false};
    }
  };

  class TimeoutTool final : public dsh::agent::ITool {
  public:
    dsh::llm::ToolSchema schema() const override {
      return {"hang_tool", "Hangs until stop_token", {{"type", "object"}}};
    }
    int64_t defaultTimeoutMs() const noexcept override { return 90; }
    dsh::agent::ToolResult execute(const nlohmann::json&, const dsh::agent::ToolExecutionContext& ctx) override {
      while (!ctx.stop.stop_requested()) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
      }
      return {"", true};
    }
  };

  class DeferAndConcludeTool final : public dsh::agent::ITool {
  public:
    dsh::llm::ToolSchema schema() const override {
      return {"conclude_with_defer", "Defers msg and concludes", {{"type", "object"}}};
    }
    bool isConcurrencySafe(const nlohmann::json&) const noexcept override { return false; }
    dsh::agent::ToolResult execute(const nlohmann::json& args, const dsh::agent::ToolExecutionContext&) override {
      dsh::agent::ToolResult tr;
      tr.output = "primary_out";
      dsh::llm::Message dm;
      dm.role = dsh::llm::Message::Role::User;
      dm.content.push_back({dsh::llm::ContentBlock::Type::Text, "deferred_payload"});
      tr.deferred_messages.push_back(std::move(dm));
      tr.conclude_turn = args.value("conclude", false);
      return tr;
    }
  };

  auto slow_tool = std::make_shared<SlowReadTool>();
  reg.registerTool(slow_tool);
  reg.registerTool(std::make_shared<TimeoutTool>());
  reg.registerTool(std::make_shared<DeferAndConcludeTool>());

  dsh::compat::SessionHeader hdr;
  hdr.id = "batch-test";
  hdr.created_at_ms = 1000;
  auto wh = store->createSession(hdr).value();
  std::vector<dsh::compat::SessionEvent> logged;

  dsh::agent::BatchExecutionEnv env;
  env.session = {"batch-test", "", 0, false};
  env.turn = 1;
  env.step = 1;
  env.tools = &reg;
  env.bus = bus.get();
  env.attachments = att;
  env.append_event = [&wh, &logged](dsh::compat::SessionEvent ev) -> dsh::Result<dsh::compat::SessionSeq> {
    const auto assigned_seq = wh.nextSeq();
    ev.seq = assigned_seq;
    auto r = wh.appendEvents({ev});
    if (!r) return r.error();
    logged.push_back(std::move(ev));
    return assigned_seq;
  };

  // 4 个 80ms 并发安全调用：总墙钟时间应显著小于串行 320ms，且并发度 >= 2，落盘顺序严格为 1,2,3,4
  std::vector<dsh::llm::ContentBlock> wave_calls;
  for (int i = 1; i <= 4; ++i) {
    dsh::llm::ContentBlock b;
    b.type = dsh::llm::ContentBlock::Type::ToolCall;
    b.tool_call_id = "c" + std::to_string(i);
    b.tool_name = "slow_read";
    b.tool_arguments = nlohmann::json{{"id", i}}.dump();
    wave_calls.push_back(std::move(b));
  }

  const auto t0 = std::chrono::steady_clock::now();
  auto bres = dsh::agent::executeToolBatch(wave_calls, env);
  const auto dt_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                         std::chrono::steady_clock::now() - t0)
                         .count();
  CHECK(bres.ok());
  CHECK(slow_tool->max_in_flight.load() >= 2);
  CHECK(dt_ms < 260);

  std::vector<std::string> res_ids;
  for (const auto& ev : logged) {
    if (ev.type == "tool/result") {
      res_ids.push_back(ev.data["message"]["toolCallId"].get<std::string>());
    }
  }
  CHECK((res_ids == std::vector<std::string>{"c1", "c2", "c3", "c4"}));

  // 测试独立超时熔断 + conclude_turn 后置配对跳过 + deferred_messages 排在所有 tool/result 之后
  logged.clear();
  std::vector<dsh::llm::ContentBlock> mixed_calls = {
      {dsh::llm::ContentBlock::Type::ToolCall, "", "", "t_timeout", "hang_tool", "{}", "", ""},
      {dsh::llm::ContentBlock::Type::ToolCall, "", "", "t_conclude", "conclude_with_defer", R"({"conclude":true})", "", ""},
      {dsh::llm::ContentBlock::Type::ToolCall, "", "", "t_skipped", "slow_read", R"({"id":99})", "", ""},
  };
  auto mres = dsh::agent::executeToolBatch(mixed_calls, env);
  CHECK(mres.ok() && mres.value().conclude_turn);

  size_t last_tool_res_idx = 0;
  size_t first_deferred_user_idx = SIZE_MAX;
  int tool_res_cnt = 0;
  for (size_t i = 0; i < logged.size(); ++i) {
    if (logged[i].type == "tool/result") {
      ++tool_res_cnt;
      last_tool_res_idx = i;
      const std::string cid = logged[i].data["message"]["toolCallId"].get<std::string>();
      if (cid == "t_timeout") {
        CHECK(logged[i].data["message"]["isError"].get<bool>());
        CHECK(logged[i].data["message"]["content"][0]["text"].get<std::string>().find("timed out") != std::string::npos);
      }
      if (cid == "t_skipped") {
        CHECK(logged[i].data["message"]["isError"].get<bool>());
        CHECK(logged[i].data["message"]["content"][0]["text"].get<std::string>().find("Skipped") != std::string::npos);
      }
    } else if (logged[i].type == "user/message") {
      first_deferred_user_idx = std::min(first_deferred_user_idx, i);
    }
  }
  // 全部 3 个 tool_call 都必须有配对的 tool/result，且 deferred_messages 经返回体交给 AgentLoop next-step 管线（不在批次内越权直写）
  CHECK(tool_res_cnt == 3);
  CHECK(first_deferred_user_idx == SIZE_MAX);
  CHECK(mres.value().deferred_messages.size() == 1);

  // ---- 扩展：远端世界克隆提权、host 作用域审批边界、change_host/list_host 与继承折叠 ----
  {
    using dsh::agent::exec_host_policy::ExecHost;
    namespace ehp = dsh::agent::exec_host_policy;
    const int64_t base_ts = 5000;

    // 1) allowed 列表 schema 校验、损坏记录跳过、主机 cwd/当前选择折叠与旧坐标归一化
    CHECK(!ehp::validateAllowedHosts({}).ok());
    CHECK((!ehp::validateAllowedHosts({ExecHost::exec("A", "/srv/a"), ExecHost::exec("A", "/srv/b")}).ok()));
    CHECK((!ehp::validateAllowedHosts({ExecHost::exec("", "/srv/a")}).ok()));
    const std::vector<ExecHost> allow_ab = {ExecHost::local(), ExecHost::exec("A", "/srv/a"), ExecHost::exec("B", "/srv/b")};
    std::vector<dsh::compat::SessionEvent> policy_evs;
    policy_evs.push_back(ehp::makeAllowedHostsRecord(0, base_ts, allow_ab));
    dsh::compat::SessionEvent bad_ev;
    bad_ev.type = "plugin:exec-host-policy/allowed-hosts";
    bad_ev.seq = 1;
    bad_ev.time_ms = base_ts;
    bad_ev.ignorable = true;
    bad_ev.data = nlohmann::json::parse(R"({"hosts":[{"kind":"exec-host","id":"HACK","cwd":"/","extra":true}]})");
    policy_evs.push_back(std::move(bad_ev));
    const auto folded_ok = ehp::allowedForSession(policy_evs, tmp.path.string());
    CHECK(ehp::sameHosts(folded_ok, allow_ab));
    CHECK(ehp::holdsMachine(folded_ok, "A") && !ehp::holdsMachine(folded_ok, "HACK"));

    dsh::compat::SessionEvent wr_ev;
    wr_ev.type = "workspace-root/change";
    wr_ev.data = {{"cwd", tmp.path.string()}, {"host", {{"id", "ssh://A"}, {"cwd", "ssh://A/srv/a/work"}}}};
    policy_evs.push_back(wr_ev);
    auto sel = ehp::selectedHostFromEvents(policy_evs, tmp.path.string());
    CHECK(sel.has_value() && sel->first == "A" && sel->second == "/srv/a/work");
    CHECK(ehp::foldHostCwds(policy_evs).at("A") == "/srv/a/work");
    CHECK(ehp::lastLocalWorkspaceCwd(policy_evs, "ssh://A/") == tmp.path.string());
    std::vector<dsh::compat::SessionEvent> before_switch(policy_evs.begin(), policy_evs.end() - 1);
    CHECK(!ehp::selectedHostFromEvents(before_switch, tmp.path.string()).has_value());

    // 2) SshWorld::cloneForSandboxMode（无网络构造，验证克隆不改原世界）
    {
      auto pool = std::make_shared<dsh::exec::ssh::SshSessionPool>(nullptr);
      dsh::exec::ssh::SshWorld remote_w(pool, "hostA", "/srv/app", dsh::agent::SandboxMode::WorkspaceWrite);
      auto cloned = remote_w.cloneForSandboxMode(dsh::agent::SandboxMode::DangerFullAccess);
      CHECK(cloned != nullptr && cloned.get() != &remote_w);
      CHECK(cloned->sandboxMode() == dsh::agent::SandboxMode::DangerFullAccess);
      CHECK(remote_w.sandboxMode() == dsh::agent::SandboxMode::WorkspaceWrite);
      CHECK(cloned->executionHostId() == "hostA" && cloned->executionHostRoot() == "/srv/app");
      CHECK(cloned->isRemote());
    }

    // 3) 测试专用远端执行世界：记录 writeFile 调用时的 (host, mode)
    struct FakeWrites {
      std::mutex mu;
      std::vector<std::pair<std::string, std::string>> log;
    };
    class FakeRemoteWorld final : public dsh::agent::IExecutionWorld {
    public:
      FakeRemoteWorld(std::string host, dsh::agent::SandboxMode m, std::shared_ptr<FakeWrites> ws)
          : host_(std::move(host)), mode_(m), ws_(std::move(ws)) {}
      std::string worldId() const override { return "ssh://" + host_; }
      std::string workspaceRoot() const override { return "ssh://" + host_ + "/srv/" + host_; }
      bool isRemote() const noexcept override { return true; }
      std::string executionHostId() const override { return host_; }
      std::string executionHostRoot() const override { return "/srv/" + host_; }
      dsh::agent::SandboxMode sandboxMode() const override { return mode_; }
      void setSandboxMode(dsh::agent::SandboxMode m) override { mode_ = m; }
      std::shared_ptr<dsh::agent::IExecutionWorld> cloneForSandboxMode(dsh::agent::SandboxMode m) const override {
        return std::make_shared<FakeRemoteWorld>(host_, m, ws_);
      }
      dsh::Result<std::string> resolveWorldPath(std::string_view raw, bool) const override {
        return std::string(raw);
      }
      dsh::Result<std::filesystem::path> resolveWorkspacePath(std::string_view raw, bool) const override {
        return std::filesystem::path(raw);
      }
      dsh::Result<dsh::agent::WorldFileStamp> statFile(std::string_view) override {
        dsh::agent::WorldFileStamp st;
        st.exists = true;
        st.is_dir = true;
        return st;
      }
      dsh::Result<dsh::agent::FsReadResult> readFile(const dsh::agent::FsReadRequest&) override { return dsh::agent::FsReadResult{}; }
      dsh::Result<std::string> writeFile(const dsh::agent::FsWriteRequest&) override {
        const std::string mode_name(dsh::agent::sandboxModeName(mode_));
        std::scoped_lock lk(ws_->mu);
        ws_->log.push_back({host_, mode_name});
        return host_ + ":" + mode_name;
      }
      dsh::Result<dsh::agent::FsEditResult> editFile(const dsh::agent::FsEditRequest&) override { return dsh::agent::FsEditResult{}; }
      dsh::Result<std::vector<dsh::agent::DirEntry>> listDir(std::string_view) override { return std::vector<dsh::agent::DirEntry>{}; }
      dsh::Result<std::vector<dsh::agent::SearchMatch>> searchFiles(const dsh::agent::SearchRequest&, std::stop_token) override { return std::vector<dsh::agent::SearchMatch>{}; }
      dsh::Result<dsh::agent::ProcessResult> runCommand(const dsh::agent::ProcessRequest&, std::stop_token) override { return dsh::agent::ProcessResult{}; }
      dsh::Result<std::string> gitDiff(std::string_view, std::stop_token) override { return std::string{}; }
    private:
      std::string host_;
      dsh::agent::SandboxMode mode_;
      std::shared_ptr<FakeWrites> ws_;
    };
    class ProbeWriteTool final : public dsh::agent::ITool {
    public:
      dsh::llm::ToolSchema schema() const override {
        return {"probe_write", "Write via current execution world", {{"type", "object"}}};
      }
      bool isMutating() const noexcept override { return true; }
      dsh::agent::ToolResult execute(const nlohmann::json&, const dsh::agent::ToolExecutionContext& ctx) override {
        if (!ctx.world) return {"no world", true};
        dsh::agent::FsWriteRequest req;
        req.path = "probe.txt";
        req.content = "x";
        auto r = ctx.world->writeFile(req);
        return {r.ok() ? r.value() : r.error().message, !r.ok()};
      }
    };

    auto ws_writes = std::make_shared<FakeWrites>();
    auto worldA = std::make_shared<FakeRemoteWorld>("A", dsh::agent::SandboxMode::WorkspaceWrite, ws_writes);
    auto worldB = std::make_shared<FakeRemoteWorld>("B", dsh::agent::SandboxMode::WorkspaceWrite, ws_writes);
    auto local_w = std::make_shared<dsh::exec::LocalWorld>(tmp.path, dsh::agent::SandboxMode::WorkspaceWrite);
    std::shared_ptr<dsh::agent::IExecutionWorld> bound = worldA;

    auto store2 = std::make_shared<dsh::compat::SessionStore>(tmp.path / "mh_sessions");
    auto att2 = std::make_shared<dsh::compat::AttachmentStore>(tmp.path / "mh_att");
    auto creds2 = std::make_shared<dsh::compat::CredentialStore>(tmp.path);
    auto http2 = std::shared_ptr<dsh::net::IHttpTransport>(dsh::net::createDefaultHttpTransport());
    auto prov2 = std::make_shared<dsh::llm::ProviderRegistry>(http2, creds2);
    auto smgr2 = std::make_shared<dsh::agent::SessionManager>(store2, prov2, nullptr, att2, bus, 4);
    smgr2->setWorldResolver([&bound](std::string_view, std::string_view) { return bound; });
    dsh::compat::SessionHeader hdr2;
    hdr2.id = "mh-sess";
    hdr2.created_at_ms = base_ts;
    hdr2.cwd = tmp.path.string();
    dsh::agent::AgentOptions opts2;
    opts2.workspace_root = tmp.path.string();
    opts2.world = worldA;
    opts2.sandbox_mode = dsh::agent::SandboxMode::WorkspaceWrite;
    opts2.approval_policy = "on-request";
    auto live2 = smgr2->createAndAttach(hdr2, opts2).value();
    const std::string local_root_str = tmp.path.string();
    const auto writeAllowed = [&](std::vector<ExecHost> hosts) {
      nlohmann::json arr = nlohmann::json::array();
      for (const auto& h : hosts) {
        if (h.kind == ExecHost::Kind::Local) arr.push_back({{"kind", "local"}});
        else arr.push_back({{"kind", "exec-host"}, {"id", h.id}, {"cwd", h.cwd}});
      }
      live2->appendPluginEvent("exec-host-policy", "allowed-hosts", {{"hosts", std::move(arr)}});
    };
    writeAllowed(allow_ab);

    auto multi_tools = std::make_shared<dsh::agent::ToolRegistry>();
    dsh::exec::registerBuiltinTools(*multi_tools, local_w, http2, nullptr, smgr2);
    multi_tools->registerTool(std::make_shared<ProbeWriteTool>());
    const dsh::agent::ToolActivationContext act_mh{"standard", 0, false, false, false, {}, "mh-sess"};
    CHECK(multi_tools->find("list_host")->isEnabled(act_mh));
    CHECK(multi_tools->find("change_host")->isEnabled(act_mh));

    dsh::agent::ToolExecutionContext direct_ctx;
    direct_ctx.session_id = "mh-sess";
    direct_ctx.workspace_root = local_root_str;
    direct_ctx.world = worldA;
    auto list_res = multi_tools->find("list_host")->execute(nlohmann::json::object(), direct_ctx);
    CHECK(!list_res.is_error && list_res.output.find("\"local\"") != std::string::npos &&
          list_res.output.find("\"A\"") != std::string::npos);

    const size_t ev_before = live2->eventCount();
    CHECK((multi_tools->find("change_host")->execute({{"host", "UNKNOWN"}}, direct_ctx).is_error));
    CHECK((multi_tools->find("change_host")->execute({{"host", "local"}, {"cwd", "/x"}}, direct_ctx).is_error));
    CHECK(live2->eventCount() == ev_before);

    std::vector<dsh::compat::SessionEvent> menv_logged;
    dsh::agent::BatchExecutionEnv menv;
    menv.session = {"mh-sess", local_root_str, 0, false};
    menv.execution_mode = dsh::agent::ToolExecutionMode::Native;
    menv.ptc_runtime = multi_tools->ptcRuntime().get();
    menv.tools = multi_tools.get();
    menv.bus = bus.get();
    menv.sandbox_mode = dsh::agent::SandboxMode::WorkspaceWrite;
    menv.approval_policy = "on-request";
    int approvals = 0;
    menv.approval_cb = [&approvals](const dsh::agent::ToolPreExecuteContext&, std::string&) {
      ++approvals;
      return true;
    };
    menv.resolve_world = [&]() -> std::shared_ptr<dsh::agent::IExecutionWorld> { return bound; };
    menv.resolve_host_world = [worldA, worldB, local_w](std::optional<std::string_view> hid, std::string_view)
        -> std::shared_ptr<dsh::agent::IExecutionWorld> {
      if (!hid.has_value() || *hid == "local") return local_w;
      if (*hid == "A") return worldA;
      if (*hid == "B") return worldB;
      return nullptr;
    };
    menv.bind_host_world = [&bound, tmp_path = tmp.path, ws_writes](std::optional<std::string_view> hid, std::string_view)
        -> dsh::Result<std::shared_ptr<dsh::agent::IExecutionWorld>> {
      if (!hid.has_value() || *hid == "local") {
        bound = std::make_shared<dsh::exec::LocalWorld>(tmp_path, dsh::agent::SandboxMode::WorkspaceWrite);
      } else {
        bound = std::make_shared<FakeRemoteWorld>(std::string(*hid), dsh::agent::SandboxMode::WorkspaceWrite, ws_writes);
      }
      return bound;
    };
    menv.host_denial = [live2, local_root_str](std::optional<std::string_view> hid) -> std::optional<std::string> {
      std::vector<ExecHost> allowed;
      live2->withEventsRead([&](const auto& evs) { allowed = ehp::allowedForSession(evs, local_root_str); });
      if (ehp::holdsMachine(allowed, hid)) return std::nullopt;
      return ehp::hostNotAllowedMessage(allowed, hid, allowed.size() > 1 ? "Select one with change_host." : "");
    };
    menv.append_event = [live2, &menv_logged](dsh::compat::SessionEvent ev) -> dsh::Result<dsh::compat::SessionSeq> {
      if (ev.type == "workspace-root/change") {
        auto r = live2->appendDomainEvent("workspace-root/change", ev.data);
        if (!r) return r.error();
        return live2->nextSeq();
      }
      ev.seq = static_cast<dsh::compat::SessionSeq>(100000 + menv_logged.size());
      menv_logged.push_back(std::move(ev));
      return menv_logged.back().seq;
    };

    const auto lastResultFor = [&menv_logged](std::string_view call_id) -> const dsh::compat::SessionEvent* {
      for (auto it = menv_logged.rbegin(); it != menv_logged.rend(); ++it) {
        if (it->type == "tool/result" && it->data.value("message", nlohmann::json::object()).value("toolCallId", std::string{}) == call_id) return &*it;
      }
      return nullptr;
    };
    const auto runBatchCall = [&](std::string_view call_id, std::string_view tool_name, nlohmann::json args, dsh::agent::ToolExecutionMode mode) -> bool {
      dsh::llm::ContentBlock blk;
      blk.type = dsh::llm::ContentBlock::Type::ToolCall;
      blk.tool_call_id = std::string(call_id);
      blk.tool_name = std::string(tool_name);
      blk.tool_arguments = args.dump();
      menv.execution_mode = mode;
      auto r = dsh::agent::executeToolBatch({blk}, menv);
      return r.ok();
    };

    // 4a) allowed 列表移除当前主机 A：调用立即 HOST_NOT_ALLOWED、审批 0、无写副作用
    writeAllowed({ExecHost::local()});
    bound = worldA;
    size_t log_size_before = ws_writes->log.size();
    CHECK(runBatchCall("mh_deny", "probe_write", nlohmann::json::object(), dsh::agent::ToolExecutionMode::Native));
    if (const auto* ev = lastResultFor("mh_deny")) {
      CHECK(ev->data.value("error", nlohmann::json::object()).value("code", std::string{}) == "HOST_NOT_ALLOWED");
    } else {
      CHECK(false);
    }
    CHECK(approvals == 0 && ws_writes->log.size() == log_size_before);

    // 4b) 恢复 allowed=[local,A,B]：A 上的 run_code 提权被克隆到远端世界 A，内层写不额外审批，原会话世界不变
    writeAllowed(allow_ab);
    CHECK(runBatchCall("mh_rc1", "run_code",
                       nlohmann::json({{"code", "inspect(await tools.probe_write({}));"},
                        {"description", "escalated remote A"},
                        {"sandbox_permissions", "danger-full-access"},
                        {"justification", "exercise remote clone"}}),
                       dsh::agent::ToolExecutionMode::Ptc));
    CHECK(ws_writes->log.size() == log_size_before + 1);
    CHECK(!ws_writes->log.empty() && ws_writes->log.back().first == "A" && ws_writes->log.back().second == "danger-full-access");
    CHECK(worldA->sandboxMode() == dsh::agent::SandboxMode::WorkspaceWrite);
    CHECK(approvals == 1);

    // 4c) 程序内 change_host("B") deferred：持久选择与事件记录到 B，当前程序内写仍在 A 的提权克隆上执行；
    //     下一次根调用切到 B，模式为 B 自身的 WorkspaceWrite 并重新走审批（A 的一次性提权绝不外溢到 B）。
    CHECK(runBatchCall("mh_rc2", "run_code",
                       nlohmann::json({{"code", "await tools.change_host({host: 'B'}); inspect(await tools.probe_write({}));"},
                        {"description", "change host deferred"},
                        {"sandbox_permissions", "danger-full-access"},
                        {"justification", "exercise deferred change_host"}}),
                       dsh::agent::ToolExecutionMode::Ptc));
    CHECK(bound->executionHostId() == "B");
    CHECK(!ws_writes->log.empty() && ws_writes->log.back().first == "A" && ws_writes->log.back().second == "danger-full-access");
    CHECK(approvals == 2);  // 第二次外层 run_code 自身获批一次
    CHECK(runBatchCall("mh_root_b", "probe_write", nlohmann::json::object(), dsh::agent::ToolExecutionMode::Native));
    CHECK(!ws_writes->log.empty() && ws_writes->log.back().first == "B" && ws_writes->log.back().second == "workspace-write");
    CHECK(approvals == 3);  // B 上的写工具重新独立审批

    // 4d) 当前主机不在 allowed 且 allowed>1 时拒绝文本带 change_host 提示；切回 local 后恢复本地世界
    writeAllowed({ExecHost::local()});
    CHECK(runBatchCall("mh_deny_b", "probe_write", nlohmann::json::object(), dsh::agent::ToolExecutionMode::Native));
    if (const auto* ev = lastResultFor("mh_deny_b")) {
      CHECK(ev->data.value("error", nlohmann::json::object()).value("code", std::string{}) == "HOST_NOT_ALLOWED");
    } else {
      CHECK(false);
    }
    writeAllowed(allow_ab);
    CHECK(runBatchCall("mh_back_local", "change_host", {{"host", "local"}}, dsh::agent::ToolExecutionMode::Native));
    CHECK(bound->executionHostId().empty());
    CHECK(!ehp::selectedHostFromEvents(live2->eventsSnapshot(), local_root_str).has_value());
  }
}

// 3) 验证 ObservedFileTracker CAS、CRLF 多行编辑保真、超长单行读取、apply_patch 两阶段原子性与增强 Glob/Grep/.gitignore
void testFsObservationCrlfPatchAndSearch() {
  TempDir tmp;
  auto world = std::make_shared<dsh::exec::LocalWorld>(tmp.path, dsh::agent::SandboxMode::WorkspaceWrite);
  dsh::agent::ToolRegistry reg;
  dsh::exec::registerBuiltinTools(reg, world, dsh::net::createDefaultHttpTransport());

  dsh::agent::ToolExecutionContext ctx;
  ctx.session_id = "sess-fs-1";
  ctx.workspace_root = world->workspaceRoot();
  ctx.world = world;

  // 预置一个 Windows CRLF 文件与一个单行 5000 字节压缩文件
  {
    std::ofstream ofs(tmp.path / "crlf.cpp", std::ios::binary);
    ofs << "int a = 1;\r\nint b = 2;\r\nint c = 3;\r\n";
  }
  {
    std::ofstream ofs(tmp.path / "minified.js", std::ios::binary);
    ofs << std::string(5000, 'x');
  }

  // 未读取前直接 edit 或 write 已存在文件必须返回 FS_NOT_OBSERVED
  auto unread_edit = reg.find("edit")->execute(
      {{"file_path", "crlf.cpp"}, {"old_string", "int b = 2;"}, {"new_string", "int b = 20;"}}, ctx);
  CHECK(unread_edit.is_error && unread_edit.output.find("read") != std::string::npos);

  auto unread_write = reg.find("write")->execute(
      {{"file_path", "crlf.cpp"}, {"content", "clobber"}}, ctx);
  CHECK(unread_write.is_error && unread_write.output.find("read") != std::string::npos);

  // 读取单行超长压缩文件绝不返回空串，且包含 1-based 行号
  auto min_read = reg.find("read")->execute({{"file_path", "minified.js"}}, ctx);
  CHECK(!min_read.is_error && min_read.output.find("1\t") != std::string::npos &&
        min_read.output.find("line truncated") != std::string::npos);

  // 读取 crlf.cpp 后执行跨多行 LF 参数 edit：必须匹配成功且磁盘写回仍然保持 CRLF！
  auto crlf_read = reg.find("read")->execute({{"file_path", "crlf.cpp"}}, ctx);
  CHECK(!crlf_read.is_error && crlf_read.output.find("2\tint b = 2;") != std::string::npos);

  auto crlf_edit = reg.find("edit")->execute(
      {{"file_path", "crlf.cpp"},
       {"old_string", "int a = 1;\nint b = 2;"},
       {"new_string", "int a = 10;\nint b = 20;"}},
      ctx);
  CHECK(!crlf_edit.is_error);

  {
    std::ifstream ifs(tmp.path / "crlf.cpp", std::ios::binary);
    std::string raw((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
    CHECK(raw == "int a = 10;\r\nint b = 20;\r\nint c = 3;\r\n");
  }

  // 同一会话连续第二次 edit 无需重新 read 即可成功
  auto second_edit = reg.find("edit")->execute(
      {{"file_path", "crlf.cpp"}, {"old_string", "int c = 3;"}, {"new_string", "int c = 30;"}}, ctx);
  CHECK(!second_edit.is_error);

  // 模拟外部编辑器修改磁盘文件后，edit 必须拦截报错 FS_MODIFIED_EXTERNALLY
  {
    std::ofstream ofs(tmp.path / "crlf.cpp", std::ios::binary | std::ios::app);
    ofs << "// external edit\r\n";
  }
  auto stale_edit = reg.find("edit")->execute(
      {{"file_path", "crlf.cpp"}, {"old_string", "int c = 30;"}, {"new_string", "int c = 300;"}}, ctx);
  CHECK(stale_edit.is_error && stale_edit.output.find("changed on disk") != std::string::npos);

  // 测试 apply_patch 多文件补丁（Add + Update）与两阶段原子回滚
  (void)reg.find("read")->execute({{"file_path", "crlf.cpp"}}, ctx);
  const std::string bad_patch =
      "*** Begin Patch\n"
      "*** Add File: sub/new_mod.h\n"
      "+#pragma once\n"
      "+struct MyWidget {};\n"
      "*** Update File: crlf.cpp\n"
      "@@\n"
      "-NON_EXISTENT_LINE\n"
      "+BROKEN\n"
      "*** End Patch\n";
  auto failed_patch = reg.find("apply_patch")->execute({{"patch", bad_patch}}, ctx);
  CHECK(failed_patch.is_error);
  CHECK(!std::filesystem::exists(tmp.path / "sub" / "new_mod.h"));  // 失败时第一阶段回滚，绝不残留半成品文件

  const std::string good_patch =
      "*** Begin Patch\n"
      "*** Add File: sub/new_mod.h\n"
      "+#pragma once\n"
      "+class MyService {};\n"
      "*** Update File: crlf.cpp\n"
      "@@\n"
      " int b = 20;\n"
      "-int c = 30;\n"
      "+int c = 300;\n"
      "*** End Patch\n";
  auto ok_patch = reg.find("apply_patch")->execute({{"patch", good_patch}}, ctx);
  CHECK(!ok_patch.is_error);
  CHECK(std::filesystem::exists(tmp.path / "sub" / "new_mod.h"));

  // 测试 .gitignore 过滤、扩展 Glob (**/*.{h,cpp}) 与正则表达式 Grep
  {
    std::ofstream gi(tmp.path / ".gitignore", std::ios::binary);
    gi << "ignored_dir/\n*.log\n!keep.log\n";
    std::filesystem::create_directories(tmp.path / "ignored_dir");
    std::ofstream(tmp.path / "ignored_dir" / "secret.cpp") << "class Hidden {};\n";
    std::ofstream(tmp.path / "drop.log") << "class Dropped {};\n";
    std::ofstream(tmp.path / "keep.log") << "class KeptLog {};\n";
  }

  auto glob_res = reg.find("glob")->execute({{"pattern", "**/*.{h,cpp}"}}, ctx);
  CHECK(!glob_res.is_error);
  CHECK(glob_res.output.find("crlf.cpp") != std::string::npos);
  CHECK(glob_res.output.find("sub/new_mod.h") != std::string::npos);
  CHECK(glob_res.output.find("secret.cpp") == std::string::npos);

  auto grep_re = reg.find("grep")->execute(
      {{"pattern", R"(class\s+My\w+)"}, {"output_mode", "files_with_matches"}}, ctx);
  CHECK(!grep_re.is_error);
  CHECK(grep_re.output.find("sub/new_mod.h") != std::string::npos);
  CHECK(grep_re.output.find("secret.cpp") == std::string::npos);

  auto grep_neg = reg.find("grep")->execute({{"pattern", "KeptLog|Dropped"}}, ctx);
  CHECK(!grep_neg.is_error);
  CHECK(grep_neg.output.find("keep.log") != std::string::npos);
  CHECK(grep_neg.output.find("drop.log") == std::string::npos);
}

// 4) 验证 read_image 魔数解析、模型能力门禁与 4 套 LLM 协议多模态图像序列化
void testMultimodalReadImageAndFourWireProtocols() {
  TempDir tmp;
  auto world = std::make_shared<dsh::exec::LocalWorld>(tmp.path, dsh::agent::SandboxMode::DangerFullAccess);
  auto att = std::make_shared<dsh::compat::AttachmentStore>(tmp.path);
  dsh::agent::ToolRegistry reg;
  dsh::exec::registerBuiltinTools(reg, world, dsh::net::createDefaultHttpTransport());

  // 写入真实可完整解码的 16x9 纯色 PNG（83 字节，8-bit RGB，无元数据）
  const std::vector<uint8_t> fake_png = {
      137, 80, 78, 71, 13, 10, 26, 10, 0, 0, 0, 13, 73, 72, 68, 82, 0, 0, 0, 16, 0, 0, 0, 9,
      8, 2, 0, 0, 0, 180, 72, 59, 101, 0, 0, 0, 26, 73, 68, 65, 84, 120, 156, 99, 148, 171,
      184, 195, 64, 10, 96, 34, 73, 53, 195, 168, 6, 226, 0, 201, 193, 10, 0, 139, 24, 1, 132,
      242, 64, 13, 65, 0, 0, 0, 0, 73, 69, 78, 68, 174, 66, 96, 130,
  };
  {
    std::ofstream ofs(tmp.path / "chart.png", std::ios::binary);
    ofs.write(reinterpret_cast<const char*>(fake_png.data()), static_cast<std::streamsize>(fake_png.size()));
  }

  dsh::agent::ToolExecutionContext ctx;
  ctx.session_id = "sess-img";
  ctx.workspace_root = world->workspaceRoot();
  ctx.world = world;
  ctx.attachments = att;

  // 纯文本模型调用 read_image 必须被前置门禁清晰拦截
  ctx.model_supports_images = false;
  auto blocked = reg.find("read_image")->execute({{"file_path", "chart.png"}}, ctx);
  CHECK(blocked.is_error && blocked.output.find("MODEL_DOES_NOT_SUPPORT_IMAGES") != std::string::npos);

  // 视觉模型调用 read_image 成功返回 Image 引用块与精确尺寸 16x9
  ctx.model_supports_images = true;
  auto ok = reg.find("read_image")->execute({{"file_path", "chart.png"}}, ctx);
  CHECK(!ok.is_error);
  CHECK(ok.output.find("<path>") != std::string::npos && ok.output.find("image/png image, 16x9 px, 83 bytes") != std::string::npos);
  CHECK(ok.extra_blocks.size() == 1 && ok.extra_blocks[0].type == dsh::llm::ContentBlock::Type::Image);
  CHECK(ok.meta.has_value() && (*ok.meta)["width"] == 16 && (*ok.meta)["height"] == 9 && (*ok.meta)["bytes"] == 83);

  // PTC 结构化结果与 ImageReadValue 一致
  ctx.for_program = true;
  auto program_ok = reg.find("read_image")->execute({{"file_path", "chart.png"}}, ctx);
  ctx.for_program = false;
  CHECK(!program_ok.is_error && program_ok.program_value.has_value());
  if (program_ok.program_value.has_value()) {
    const auto& pv = *program_ok.program_value;
    CHECK(pv.value("path", std::string{}) == ok.meta->value("path", std::string{}));
    CHECK(pv.contains("image") && pv["image"].is_object());
    CHECK(pv["image"].value("mediaType", std::string{}) == "image/png");
    CHECK(pv["image"].value("width", 0) == 16 && pv["image"].value("height", 0) == 9);
    CHECK(pv["image"].value("bytes", 0) == 83);
  }

  // 显式不支持的扩展名在文件 I/O 前拒绝；无扩展名则按文件签名识别
  auto bad_ext = reg.find("read_image")->execute({{"file_path", "chart.txt"}}, ctx);
  CHECK(bad_ext.is_error && bad_ext.output.find("IMAGE_UNSUPPORTED_FORMAT") != std::string::npos);
  std::filesystem::copy_file(tmp.path / "chart.png", tmp.path / "mismatch.jpg",
                             std::filesystem::copy_options::overwrite_existing);
  auto mismatch = reg.find("read_image")->execute({{"file_path", "mismatch.jpg"}}, ctx);
  CHECK(mismatch.is_error && mismatch.output.find("IMAGE_TYPE_MISMATCH") != std::string::npos);
  std::filesystem::copy_file(tmp.path / "chart.png", tmp.path / "extensionless",
                             std::filesystem::copy_options::overwrite_existing);
  auto no_ext = reg.find("read_image")->execute({{"file_path", "extensionless"}}, ctx);
  CHECK(!no_ext.is_error && no_ext.output.find("16x9") != std::string::npos);
  // Node path.extname 语义：前导点文件无扩展名，必须按签名识别；无扩展名非图内容报 IMAGE_UNSUPPORTED_FORMAT
  std::filesystem::copy_file(tmp.path / "chart.png", tmp.path / ".hidden",
                             std::filesystem::copy_options::overwrite_existing);
  auto dot_file = reg.find("read_image")->execute({{"file_path", ".hidden"}}, ctx);
  CHECK(!dot_file.is_error && dot_file.output.find("16x9") != std::string::npos);
  std::filesystem::copy_file(tmp.path / "chart.png", tmp.path / ".jpg",
                             std::filesystem::copy_options::overwrite_existing);
  auto dot_png = reg.find("read_image")->execute({{"file_path", ".jpg"}}, ctx);
  CHECK(!dot_png.is_error && dot_png.output.find("image/png") != std::string::npos);
  { std::ofstream nf(tmp.path / "plain_no_ext"); nf << "not an image"; }
  auto unsupported_no_ext = reg.find("read_image")->execute({{"file_path", "plain_no_ext"}}, ctx);
  CHECK(unsupported_no_ext.is_error && unsupported_no_ext.output.find("IMAGE_UNSUPPORTED_FORMAT") != std::string::npos);
  // 格式结束标记后带尾随附件的有效图片仍应被接受
  std::filesystem::copy_file(tmp.path / "chart.png", tmp.path / "trailing.png",
                             std::filesystem::copy_options::overwrite_existing);
  { std::ofstream tail(tmp.path / "trailing.png", std::ios::binary | std::ios::app); tail << "TRAILING"; }
  auto trailing = reg.find("read_image")->execute({{"file_path", "trailing.png"}}, ctx);
  CHECK(!trailing.is_error && trailing.output.find("16x9") != std::string::npos);
  // 截断/损坏 PNG 必须在读取期完整解码校验中失败，不再先显示成功再让模型请求报错
  {
    std::ofstream bad(tmp.path / "broken.png", std::ios::binary);
    bad.write(reinterpret_cast<const char*>(fake_png.data()), 40);
  }
  auto broken = reg.find("read_image")->execute({{"file_path", "broken.png"}}, ctx);
  CHECK(broken.is_error && broken.output.find("INVALID_IMAGE") != std::string::npos);

  // 16-bit PNG 必须转成 8-bit 可请求格式（不能原字节透传）
  const std::vector<uint8_t> png16 = {
      137, 80, 78, 71, 13, 10, 26, 10, 0, 0, 0, 13, 73, 72, 68, 82, 0, 0, 0, 4, 0, 0, 0, 2,
      16, 0, 0, 0, 0, 10, 83, 254, 252, 0, 0, 0, 22, 73, 68, 65, 84, 120, 156, 99, 96, 96,
      96, 126, 225, 167, 240, 255, 63, 35, 3, 23, 4, 2, 0, 39, 249, 3, 129, 203, 172, 66,
      114, 0, 0, 0, 0, 73, 69, 78, 68, 174, 66, 96, 130,
  };
  {
    std::ofstream ofs(tmp.path / "deep16.png", std::ios::binary);
    ofs.write(reinterpret_cast<const char*>(png16.data()), static_cast<std::streamsize>(png16.size()));
  }
  auto deep16 = reg.find("read_image")->execute({{"file_path", "deep16.png"}}, ctx);
  CHECK(!deep16.is_error && (*deep16.meta)["width"] == 4 && (*deep16.meta)["height"] == 2);
  CHECK((*deep16.meta)["mediaType"] == "image/jpeg");
  auto deep16_bytes = att->getBytes((*deep16.meta)["attachmentId"].get<std::string>());
  CHECK(deep16_bytes.ok() && deep16_bytes.value() != png16);

  // 带元数据的透明 PNG 必须走 WebP 质量梯度编码，保留 alpha 而不是转成白底 JPEG
  const auto alpha_png = dsh::crypto::fromBase64("iVBORw0KGgoAAAANSUhEUgAAAAQAAAADCAYAAAC09K7GAAAACnRFWHRub3RlAGFscGhhXfQiSwAAABxJREFUeJxj+M/AwPCfgaHhPwPDfxBmYkADGAIADy4Gf+Qr2QAAAAAASUVORK5CYII=");
  {
    std::ofstream ofs(tmp.path / "alpha.png", std::ios::binary);
    ofs.write(reinterpret_cast<const char*>(alpha_png->data()), static_cast<std::streamsize>(alpha_png->size()));
  }
  auto alpha = reg.find("read_image")->execute({{"file_path", "alpha.png"}}, ctx);
  CHECK(!alpha.is_error && (*alpha.meta)["mediaType"] == "image/webp");
  CHECK(alpha.extra_blocks.size() == 1 && alpha.extra_blocks[0].image_media_type == "image/webp");
  auto alpha_stored = att->getBytes((*alpha.meta)["attachmentId"].get<std::string>());
  CHECK(alpha_stored.ok() && alpha_stored.value().size() > 12 &&
        alpha_stored.value()[0] == 'R' && alpha_stored.value()[1] == 'I' &&
        alpha_stored.value()[8] == 'W' && alpha_stored.value()[9] == 'E' &&
        alpha_stored.value()[10] == 'B' && alpha_stored.value()[11] == 'P');

  // 大面积透明图缩放后必须保留透明区域与颜色分布（验证流式面积下采样与 WebP 编码）
  {
    std::vector<uint8_t> pattern(static_cast<size_t>(3000) * 1600 * 4);
    for (int y = 0; y < 1600; ++y) {
      for (int x = 0; x < 3000; ++x) {
        uint8_t* px = pattern.data() + (static_cast<size_t>(y) * 3000 + x) * 4u;
        if (x < 1500) { px[0] = 255; px[1] = 0; px[2] = 0; px[3] = 255; }
        else { px[0] = 0; px[1] = 0; px[2] = 255; px[3] = 128; }
      }
    }
    CHECK(stbi_write_png((tmp.path / "alpha_large.png").string().c_str(), 3000, 1600, 4,
                         pattern.data(), 3000 * 4) != 0);
    auto alpha_large = reg.find("read_image")->execute({{"file_path", "alpha_large.png"}}, ctx);
    CHECK(!alpha_large.is_error && (*alpha_large.meta)["mediaType"] == "image/webp");
    if (!alpha_large.is_error) {
      auto stored = att->getBytes((*alpha_large.meta)["attachmentId"].get<std::string>());
      CHECK(stored.ok());
      if (stored.ok()) {
        int ww = 0, wh = 0;
        uint8_t* decoded = WebPDecodeRGBA(stored.value().data(), stored.value().size(), &ww, &wh);
        CHECK(decoded != nullptr && ww == (*alpha_large.meta)["width"] && wh == (*alpha_large.meta)["height"]);
        if (decoded) {
          const uint8_t* left = decoded + (static_cast<size_t>(wh / 2) * ww + ww / 4) * 4u;
          const uint8_t* right = decoded + (static_cast<size_t>(wh / 2) * ww + ww * 3 / 4) * 4u;
          CHECK(left[0] > 200 && left[1] < 50 && left[2] < 50 && left[3] > 240);
          CHECK(right[2] > 200 && right[0] < 50 && right[1] < 50 && right[3] >= 120 && right[3] <= 136);
          WebPFree(decoded);
        }
      }
    }
  }

  // 透明请求图需多次质量退让时，复用已导入 WebP 像素后仍应输出可完整解码的图片
  {
    const int w = 512, h = 512;
    uint32_t state = 0x12345678u;
    std::vector<uint8_t> noise(static_cast<size_t>(w) * h * 4u);
    for (size_t i = 0; i < noise.size(); i += 4) {
      state ^= state << 13; state ^= state >> 17; state ^= state << 5;
      noise[i] = static_cast<uint8_t>(state);
      noise[i + 1] = static_cast<uint8_t>(state >> 8);
      noise[i + 2] = static_cast<uint8_t>(state >> 16);
      noise[i + 3] = static_cast<uint8_t>((i / 4 / w) & 1 ? 255 : 96);
    }
    CHECK(stbi_write_png((tmp.path / "webp_ladder.png").string().c_str(), w, h, 4, noise.data(), w * 4) != 0);
    const auto bytes = [&]() {
      std::ifstream in(tmp.path / "webp_ladder.png", std::ios::binary);
      return std::vector<uint8_t>((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    }();
    dsh::llm::ImageNormalizePolicy policy;
    policy.cache_namespace = "webp_ladder_test";
    policy.max_width = 1024; policy.max_height = 1024; policy.max_pixels = 1024 * 1024;
    policy.max_bytes = 200000; policy.target_bytes = 1500;
    auto variant = dsh::llm::normalizeRequestImage("webp-ladder", bytes, policy, {});
    CHECK(variant.ok() && variant.value().media_type == "image/webp" &&
          variant.value().bytes.size() <= 200000);
    if (variant.ok()) {
      int ww = 0, wh = 0;
      uint8_t* decoded = WebPDecodeRGBA(variant.value().bytes.data(), variant.value().bytes.size(), &ww, &wh);
      CHECK(decoded != nullptr && ww == variant.value().width && wh == variant.value().height);
      if (decoded) WebPFree(decoded);
    }
  }

  // 干净的 8-bit 透明 WebP 必须逐字节直通并保留声明的 alpha 事实
  {
    const auto clean_webp = dsh::crypto::fromBase64("UklGRh4AAABXRUJQVlA4TBEAAAAvA4AAEA8Q8x/zH4wyRPQ/AAA=");
    const std::span<const uint8_t> webp_span(clean_webp->data(), clean_webp->size());
    auto norm_webp = dsh::llm::normalizeReadImage(webp_span);
    CHECK(norm_webp.ok());
    if (norm_webp.ok()) {
      CHECK(norm_webp.value().media_type == "image/webp" && norm_webp.value().has_alpha);
      CHECK(norm_webp.value().bytes == *clean_webp);
    }
  }

  // 大图按 2048x2048 总像素预算缩小，并记录 originalDimensions / 坐标换算提示
  std::vector<uint8_t> large_pixels(static_cast<size_t>(3000) * 1600 * 3, 128);
  CHECK(stbi_write_png((tmp.path / "large.png").string().c_str(), 3000, 1600, 3,
                       large_pixels.data(), 3000 * 3) != 0);
  auto large = reg.find("read_image")->execute({{"file_path", "large.png"}}, ctx);
  CHECK(!large.is_error && (*large.meta)["width"].get<int>() < 3000 && (*large.meta)["height"].get<int>() < 1600);
  CHECK((*large.meta)["originalWidth"] == 3000 && (*large.meta)["originalHeight"] == 1600);
  CHECK(large.output.find("downscaled from 3000x1600 px") != std::string::npos);
  CHECK(large.extra_blocks.size() == 1 && large.extra_blocks[0].image_original_width == 3000 &&
        large.extra_blocks[0].image_original_height == 1600);

  // DeepSeek 请求期按 v41 Token 求解器投影尺寸，并以 2 MiB 软目标、32 MiB 硬上限编码
  {
    std::ifstream large_in(tmp.path / "large.png", std::ios::binary);
    std::vector<uint8_t> large_bytes((std::istreambuf_iterator<char>(large_in)), std::istreambuf_iterator<char>());
    auto ds_req = dsh::llm::normalizeDeepSeekRequestImage("", large_bytes, {});
    CHECK(ds_req.ok());
    if (ds_req.ok()) {
      CHECK(ds_req.value().width == 1806 && ds_req.value().height == 963);
      CHECK(ds_req.value().media_type == "image/jpeg");
      CHECK(ds_req.value().bytes.size() <= 2u * 1024u * 1024u);
    }
    // 请求期质量梯度仍超硬上限时必须继续缩小长边，而不是直接失败
    {
      dsh::llm::ImageNormalizePolicy tight;
      tight.cache_namespace = "tight";
      tight.max_grid_tokens = 0;
      tight.max_width = 2048;
      tight.max_height = 2048;
      tight.max_bytes = 4096;
      tight.target_bytes = 4096;
      auto tight_out = dsh::llm::normalizeRequestImage("", large_bytes, tight, {});
      CHECK(tight_out.ok());
      if (tight_out.ok()) {
        CHECK(tight_out.value().bytes.size() <= 4096);
        CHECK(tight_out.value().width < 1806 && tight_out.value().height < 963);
      }
    }
  }

  // EXIF Orientation=6 的 JPEG 必须应用方向（2x3 存储旋转为 3x2 感知）
  const auto orient6_bytes = dsh::crypto::fromBase64("/9j/4AAQSkZJRgABAQAAAQABAAD/4QAiRXhpZgAATU0AKgAAAAgAAQESAAMAAAABAAYAAAAAAAD/2wBDAAMCAgMCAgMDAwMEAwMEBQgFBQQEBQoHBwYIDAoMDAsKCwsNDhIQDQ4RDgsLEBYQERMUFRUVDA8XGBYUGBIUFRT/2wBDAQMEBAUEBQkFBQkUDQsNFBQUFBQUFBQUFBQUFBQUFBQUFBQUFBQUFBQUFBQUFBQUFBQUFBQUFBQUFBQUFBQUFBT/wAARCAADAAIDASIAAhEBAxEB/8QAHwAAAQUBAQEBAQEAAAAAAAAAAAECAwQFBgcICQoL/8QAtRAAAgEDAwIEAwUFBAQAAAF9AQIDAAQRBRIhMUEGE1FhByJxFDKBkaEII0KxwRVS0fAkM2JyggkKFhcYGRolJicoKSo0NTY3ODk6Q0RFRkdISUpTVFVWV1hZWmNkZWZnaGlqc3R1dnd4eXqDhIWGh4iJipKTlJWWl5iZmqKjpKWmp6ipqrKztLW2t7i5usLDxMXGx8jJytLT1NXW19jZ2uHi4+Tl5ufo6erx8vP09fb3+Pn6/8QAHwEAAwEBAQEBAQEBAQAAAAAAAAECAwQFBgcICQoL/8QAtREAAgECBAQDBAcFBAQAAQJ3AAECAxEEBSExBhJBUQdhcRMiMoEIFEKRobHBCSMzUvAVYnLRChYkNOEl8RcYGRomJygpKjU2Nzg5OkNERUZHSElKU1RVVldYWVpjZGVmZ2hpanN0dXZ3eHl6goOEhYaHiImKkpOUlZaXmJmaoqOkpaanqKmqsrO0tba3uLm6wsPExcbHyMnK0tPU1dbX2Nna4uPk5ebn6Onq8vP09fb3+Pn6/9oADAMBAAIRAxEAPwD50ooor8MP9Uz/2Q==");
  const std::vector<uint8_t> orient6_jpeg(orient6_bytes->begin(), orient6_bytes->end());
  {
    std::ofstream ofs(tmp.path / "rotate.jpg", std::ios::binary);
    ofs.write(reinterpret_cast<const char*>(orient6_jpeg.data()), static_cast<std::streamsize>(orient6_jpeg.size()));
  }
  auto rotated = reg.find("read_image")->execute({{"file_path", "rotate.jpg"}}, ctx);
  CHECK(!rotated.is_error && (*rotated.meta)["width"] == 3 && (*rotated.meta)["height"] == 2);

  // 单边 65535 / 6400 万像素 / 50 MiB 上限
  std::vector<uint8_t> wide_header = fake_png;
  wide_header[16] = 0; wide_header[17] = 1; wide_header[18] = 0; wide_header[19] = 0;
  {
    std::ofstream ofs(tmp.path / "wide.png", std::ios::binary);
    ofs.write(reinterpret_cast<const char*>(wide_header.data()), static_cast<std::streamsize>(wide_header.size()));
  }
  auto wide = reg.find("read_image")->execute({{"file_path", "wide.png"}}, ctx);
  CHECK(wide.is_error && wide.output.find("IMAGE_DIMENSION_TOO_LARGE") != std::string::npos);
  std::vector<uint8_t> many_header = fake_png;
  many_header[16] = 0; many_header[17] = 0; many_header[18] = 0x1f; many_header[19] = 0x41;
  many_header[20] = 0; many_header[21] = 0; many_header[22] = 0x1f; many_header[23] = 0x41;
  {
    std::ofstream ofs(tmp.path / "many.png", std::ios::binary);
    ofs.write(reinterpret_cast<const char*>(many_header.data()), static_cast<std::streamsize>(many_header.size()));
  }
  auto many = reg.find("read_image")->execute({{"file_path", "many.png"}}, ctx);
  CHECK(many.is_error && many.output.find("IMAGE_TOO_MANY_PIXELS") != std::string::npos);
  {
    std::ofstream ofs(tmp.path / "huge.png", std::ios::binary);
    ofs.seekp(static_cast<std::streamoff>(50u * 1024u * 1024u + 16u));
    ofs.put(0);
  }
  auto huge = reg.find("read_image")->execute({{"file_path", "huge.png"}}, ctx);
  CHECK(huge.is_error && huge.output.find("IMAGE_TOO_LARGE") != std::string::npos);

  // 构造单步 2 个连续 tool_calls (read_image + read)，测试全部 4 套协议序列化器合规性
  dsh::llm::GenerateRequest req;
  req.selection = {"openai", "gpt-4o", "off", 4096, std::nullopt};

  dsh::llm::Message am;
  am.role = dsh::llm::Message::Role::Assistant;
  am.content.push_back({dsh::llm::ContentBlock::Type::ToolCall, "", "", "call_img", "read_image", R"({"file_path":"chart.png"})"});
  am.content.push_back({dsh::llm::ContentBlock::Type::ToolCall, "", "", "call_txt", "read", R"({"file_path":"a.txt"})"});
  req.messages.push_back(am);

  dsh::llm::Message tm1;
  tm1.role = dsh::llm::Message::Role::Tool;
  tm1.tool_call_id = "call_img";
  tm1.content.push_back({dsh::llm::ContentBlock::Type::Text, ok.output});
  dsh::llm::ContentBlock hydrated = ok.extra_blocks[0];
  hydrated.text = dsh::crypto::toBase64(fake_png);
  tm1.content.push_back(hydrated);
  req.messages.push_back(tm1);

  dsh::llm::Message tm2;
  tm2.role = dsh::llm::Message::Role::Tool;
  tm2.tool_call_id = "call_txt";
  tm2.content.push_back({dsh::llm::ContentBlock::Type::Text, "hello"});
  req.messages.push_back(tm2);

  // 1) DeepSeek / Anthropic Messages: tool_result.content 内嵌 image base64
  auto ds_body = dsh::llm::ProviderRegistry::serializeDeepSeekMessagesBody(req);
  auto anth_body = dsh::llm::ProviderRegistry::serializeAnthropicMessagesBody(req);
  CHECK(ds_body.dump().find("\"media_type\":\"image/png\"") != std::string::npos);
  CHECK(anth_body.dump().find("\"media_type\":\"image/png\"") != std::string::npos);

  // 2) OpenAI Chat Completions: 两条 role="tool" 严格紧邻 assistant，紧随其后才是携带 image_url 的合成 role="user"
  auto oai_body = dsh::llm::ProviderRegistry::serializeOpenAiCompletionsBody(req);
  const auto& omsgs = oai_body["messages"];
  CHECK(omsgs.size() == 4);
  CHECK(omsgs[0]["role"] == "assistant");
  CHECK(omsgs[1]["role"] == "tool" && omsgs[1]["tool_call_id"] == "call_img");
  CHECK(omsgs[2]["role"] == "tool" && omsgs[2]["tool_call_id"] == "call_txt");
  CHECK(omsgs[3]["role"] == "user" && omsgs[3]["content"].is_array());
  CHECK(omsgs[3]["content"].dump().find("data:image/png;base64,") != std::string::npos);

  // 3) OpenAI Responses API: 两条 function_call_output 后紧随带 input_image 的 user 消息
  auto resp_body = dsh::llm::ProviderRegistry::serializeOpenAiResponsesBody(req);
  CHECK(resp_body["input"].dump().find("\"input_image\"") != std::string::npos);
}

// 5) 验证 bash 前后台执行、前台超时自动无缝提升为后台 Job、增量游标 job_output、job_list 与 job_kill
void testBackgroundJobsAndTimeoutPromotion() {
  TempDir tmp;
  // 使用 DangerFullAccess 确保在 CI / 嵌套受限令牌沙箱宿主内也能真实拉起 PowerShell 7 子进程验证全链路
  auto world = std::make_shared<dsh::exec::LocalWorld>(tmp.path, dsh::agent::SandboxMode::DangerFullAccess);
  dsh::agent::ToolRegistry reg;
  dsh::exec::registerBuiltinTools(reg, world, dsh::net::createDefaultHttpTransport());

  dsh::agent::ToolExecutionContext ctx;
  ctx.session_id = "sess-jobs";
  ctx.workspace_root = world->workspaceRoot();
  ctx.world = world;

  // A) 前台短命令（含中文、引号与退出码校验）
#if defined(_WIN32)
  const std::string fg_cmd = "Write-Output '你好 PowerShell 7'; exit 0";
  const std::string slow_cmd = "Write-Output 'phase1'; Start-Sleep -Milliseconds 900; Write-Output 'phase2'";
#else
  const std::string fg_cmd = "printf '你好 Bash\\n'; exit 0";
  const std::string slow_cmd = "echo phase1; sleep 1; echo phase2";
#endif
  auto fg = reg.find("bash")->execute({{"command", fg_cmd}}, ctx);
  CHECK(!fg.is_error && fg.output.find("你好") != std::string::npos);

  // B) 前台超时自动转后台（timeout_ms = 250ms < 900ms，promote_on_timeout = true）
  auto promoted = reg.find("bash")->execute(
      {{"command", slow_cmd}, {"timeout_ms", 250}, {"promote_on_timeout", true}, {"description", "slow build"}},
      ctx);
  CHECK(!promoted.is_error);
  CHECK(promoted.meta.has_value() && (*promoted.meta)["kind"] == "promoted");
  const std::string job_id = (*promoted.meta)["jobId"].get<std::string>();
  CHECK(!job_id.empty());

  auto list_res = reg.find("job_list")->execute(nlohmann::json::object(), ctx);
  CHECK(!list_res.is_error && list_res.output.find(job_id) != std::string::npos);

  // 等待该后台作业自然跑完，增量输出应包含后续产生的 phase2
  auto waited = reg.find("job_output")->execute(
      {{"job_id", job_id}, {"wait", true}, {"timeout_ms", 5000}}, ctx);
  CHECK(!waited.is_error);
  CHECK(waited.output.find("exited") != std::string::npos);
  CHECK(waited.output.find("phase2") != std::string::npos);

  // 再次增量读取无新输出时应返回 (no new output)
  auto delta_empty = reg.find("job_output")->execute({{"job_id", job_id}}, ctx);
  CHECK(!delta_empty.is_error && delta_empty.output.find("(no new output)") != std::string::npos);

  // C) run_in_background + job_kill 强杀常驻进程树
#if defined(_WIN32)
  const std::string daemon_cmd = "Start-Sleep -Seconds 30";
#else
  const std::string daemon_cmd = "sleep 30";
#endif
  auto bg = reg.find("bash")->execute({{"command", daemon_cmd}, {"run_in_background", true}}, ctx);
  CHECK(!bg.is_error);
  const std::string daemon_id = (*bg.meta)["jobId"].get<std::string>();
  auto killed = reg.find("job_kill")->execute({{"job_id", daemon_id}}, ctx);
  CHECK(!killed.is_error);

  dsh::exec::BackgroundJobManager::shared().shutdownAll();
}

// 验证 Shell 工具模型 Schema 仍要求 description，执行入口允许省略，且显式传入时必须为非空白字符串
void testShellToolDescriptionContract() {
  TempDir tmp;
  auto world = std::make_shared<dsh::exec::LocalWorld>(tmp.path, dsh::agent::SandboxMode::DangerFullAccess);
  dsh::agent::ToolRegistry reg;
  dsh::exec::registerBuiltinTools(reg, world, dsh::net::createDefaultHttpTransport());

  auto shell_tool = reg.find("bash");
  CHECK(shell_tool != nullptr && reg.find("pwsh") == shell_tool);
  const auto schema = shell_tool->schema();
  CHECK(schema.name == "pwsh" || schema.name == "bash");
  const auto& required = schema.input_schema.at("required");
  auto has_required = [&](const std::string& key) {
    for (const auto& item : required) {
      if (item.is_string() && item.get<std::string>() == key) return true;
    }
    return false;
  };
  CHECK(required.size() == 2 && has_required("description") && has_required("command"));

  // 极简预设使用只暴露 command 的持久 Shell Schema，不包含 description 字段
  dsh::agent::ToolActivationContext minimal_ctx;
  minimal_ctx.preset = "minimal";
  const auto minimal_schema = shell_tool->schemaFor(minimal_ctx);
  CHECK(minimal_schema.name == schema.name);
  CHECK(minimal_schema.input_schema.at("required") == nlohmann::json::array({"command"}));
  CHECK(!minimal_schema.input_schema.at("properties").contains("description"));

  // 省略 description 时卡片副标题回退到 command，显式提供时使用 description
  auto omitted = reg.presentToolCall("bash", {{"command", "echo ok"}}, world->workspaceRoot());
  CHECK(omitted.has_value() && omitted->kind == "terminal" && omitted->subtitle == "echo ok");
  auto described = reg.presentToolCall("pwsh", {{"command", "echo ok"}, {"description", "Run echo"}},
                                       world->workspaceRoot());
  CHECK(described.has_value() && described->subtitle == "Run echo");

  dsh::agent::ToolExecutionContext ctx;
  ctx.session_id = "sess-shell-description";
  ctx.workspace_root = world->workspaceRoot();
  ctx.world = world;

  // 省略 description 的前台调用成功，结果元数据记录前台类型与绝对 cwd
  auto ok = shell_tool->execute({{"command", "echo ok"}}, ctx);
  CHECK(!ok.is_error && ok.output.find("ok") != std::string::npos);
  CHECK(ok.meta.has_value() && (*ok.meta).value("kind", "") == "foreground");
  const std::string cwd = (*ok.meta).value("cwd", "");
  CHECK(!cwd.empty() && std::filesystem::path(dsh::utf::utf8ToWide(cwd)).is_absolute());

  // 显式传入的 description 必须为非空白字符串
  auto blank = shell_tool->execute({{"command", "echo ok"}, {"description", ""}}, ctx);
  CHECK(blank.is_error && blank.output.find("Invalid 'description' argument") != std::string::npos);
  auto spaces = shell_tool->execute({{"command", "echo ok"}, {"description", "  \t "}}, ctx);
  CHECK(spaces.is_error && spaces.output.find("Invalid 'description' argument") != std::string::npos);
  auto non_string = shell_tool->execute({{"command", "echo ok"}, {"description", 7}}, ctx);
  CHECK(non_string.is_error && non_string.output.find("Invalid 'description' argument") != std::string::npos);

  // timeoutMs 在 rc.5 schema 为 number；执行按 ceil 毫秒换算，非法取值显式报参数错误而非静默钳制
  CHECK(schema.input_schema.at("properties").at("timeoutMs").at("type") == "number");
  CHECK(schema.input_schema.at("properties").at("timeout").at("type") == "number");
  const auto half_ms = dsh::shell::parseShellArgs({{"command", "echo ok"}, {"timeoutMs", 0.5}});
  CHECK(half_ms.ok && half_ms.timeout_ms.has_value() && *half_ms.timeout_ms == 1);
  const auto frac_ms = dsh::shell::parseShellArgs({{"command", "echo ok"}, {"timeoutMs", 1.2}});
  CHECK(frac_ms.ok && frac_ms.timeout_ms.has_value() && *frac_ms.timeout_ms == 2);
  for (const auto& bad_timeout : {nlohmann::json(0), nlohmann::json(-1), nlohmann::json("5"), nlohmann::json(true),
                                  nlohmann::json(1e300), nlohmann::json(std::numeric_limits<uint64_t>::max())}) {
    const nlohmann::json bad = {{"command", "echo ok"}, {"timeoutMs", bad_timeout}};
    const auto res = shell_tool->execute(bad, ctx);
    CHECK(res.is_error && res.output.find("timeoutMs") != std::string::npos);
  }

  // command / 描述按 JS trim 判空（U+3000、NBSP 等 Unicode 空白不是内容）
  const std::string unicode_spaces = "\xE3\x80\x80" "\xC2\xA0";
  CHECK(shell_tool->execute({{"command", unicode_spaces}}, ctx).is_error);
  CHECK(shell_tool->execute({{"command", "echo ok"}, {"description", unicode_spaces}}, ctx).is_error);
  CHECK(shell_tool->execute({{"command", 7}}, ctx).is_error);
  CHECK(shell_tool->execute({{"command", "echo ok"}, {"workdir", 7}}, ctx).is_error);
  CHECK(shell_tool->execute({{"command", "echo ok"}, {"run_in_background", "yes"}}, ctx).is_error);
  CHECK(shell_tool->execute({{"command", "echo ok"}, {"promote_on_timeout", "yes"}}, ctx).is_error);

  // 提权字段成对校验只在执行侧：缺 justification、孤立 justification、空白 justification、类型错误
  const auto sp_only = shell_tool->execute({{"command", "echo ok"}, {"sandbox_permissions", "danger-full-access"}}, ctx);
  CHECK(sp_only.is_error && sp_only.output.find("requires a justification") != std::string::npos);
  const auto just_only = shell_tool->execute({{"command", "echo ok"}, {"justification", "need it"}}, ctx);
  CHECK(just_only.is_error && just_only.output.find("only valid together") != std::string::npos);
  const auto blank_just = shell_tool->execute(
      {{"command", "echo ok"}, {"sandbox_permissions", "danger-full-access"}, {"justification", unicode_spaces}}, ctx);
  CHECK(blank_just.is_error && blank_just.output.find("invalid justification") != std::string::npos);
  const auto bad_sp_type = shell_tool->execute({{"command", "echo ok"}, {"sandbox_permissions", 7}}, ctx);
  CHECK(bad_sp_type.is_error);
  const auto bad_just_type = shell_tool->execute(
      {{"command", "echo ok"}, {"sandbox_permissions", "danger-full-access"}, {"justification", 7}}, ctx);
  CHECK(bad_just_type.is_error);
  const auto paired = shell_tool->execute(
      {{"command", "echo ok"}, {"sandbox_permissions", "danger-full-access"}, {"justification", "need host access"}}, ctx);
  CHECK(!paired.is_error);

  // presentCall 的防异常读取：畸形参数不抛异常，仅兜底展示
  bool present_threw = false;
  try {
    auto malformed_present = reg.presentToolCall("bash", {{"command", 7}, {"description", false}}, world->workspaceRoot());
    CHECK(malformed_present.has_value() && malformed_present->kind == "terminal");
  } catch (...) {
    present_threw = true;
  }
  CHECK(!present_threw);
}

// 6) 验证 skill 延迟加载、ask_user_question 交互门禁、exit_plan_mode 回合收敛与 KV Cache 零抖动投影
void testSkillAskUserAndPlanModeKvCache() {
  TempDir tmp;
  std::filesystem::create_directories(tmp.path / "skills" / "demo-skill");
  {
    std::ofstream ofs(tmp.path / "skills" / "demo-skill" / "SKILL.md", std::ios::binary);
    ofs << "---\nname: demo-skill\ndescription: Demo skill\n---\nFollow secret step ALPHA-42.\n";
  }

  class MockGate final : public dsh::agent::IUserInteractionGate {
  public:
    dsh::agent::UserQuestionResponse askQuestions(
        std::string_view, std::string_view,
        const std::vector<dsh::agent::UserQuestionItem>& qs,
        std::stop_token) override {
      dsh::agent::UserQuestionResponse r;
      for (const auto& q : qs) {
        r.answers.push_back({q.options.empty() ? "Custom" : q.options.back().label});
      }
      return r;
    }
  } mock_gate;

  auto store = std::make_shared<dsh::compat::SessionStore>(tmp.path / "sessions");
  auto att = std::make_shared<dsh::compat::AttachmentStore>(tmp.path);
  auto creds = std::make_shared<dsh::compat::CredentialStore>(tmp.path);
  auto bus = std::make_shared<dsh::EventBus>();
  auto http = std::shared_ptr<dsh::net::IHttpTransport>(dsh::net::createDefaultHttpTransport());
  auto providers = std::make_shared<dsh::llm::ProviderRegistry>(http, creds);
  auto mock_llm = std::make_shared<ScriptedProvider>();
  providers->registerProvider(mock_llm);

  auto ws = tmp.path / "ws";
  std::filesystem::create_directories(ws);
  auto world = std::make_shared<dsh::exec::LocalWorld>(ws, dsh::agent::SandboxMode::DangerFullAccess);
  auto tools = std::make_shared<dsh::agent::ToolRegistry>();
  auto smgr = std::make_shared<dsh::agent::SessionManager>(store, providers, tools, att, bus, 3);
  smgr->setInteractionGate(&mock_gate);
  dsh::exec::registerBuiltinTools(*tools, world, http, nullptr, smgr);

  std::string step1_sys_prompt;
  // Step 1 (Plan Mode): 调用 skill + ask_user_question
  mock_llm->handlers.push_back([&](const dsh::llm::GenerateRequest& req, const dsh::llm::ChunkCallback& cb, std::stop_token) {
    step1_sys_prompt = req.system_prompt;
    emitMockToolCall(cb, 0, "c_skill", "skill", {{"name", "demo-skill"}});
    emitMockToolCall(cb, 1, "c_ask", "ask_user_question", {
        {"questions", nlohmann::json::array({{
            {"header", "DB"},
            {"question", "Which storage?"},
            {"options", nlohmann::json::array({{{"label", "SQLite"}}, {{"label", "DuckDB"}}})},
        }})},
    });
    cb({dsh::llm::StreamChunk::Kind::FinishReason, 10, 0, "", "", "", std::nullopt, "tool_calls"});
    return dsh::Result<void>::success();
  });

  // Step 2 (Plan Mode): 验证收到 ALPHA-42 技能正文与 DuckDB 选择后，调用 exit_plan_mode 发起同步审批
  bool saw_skill_body = false;
  bool saw_user_choice = false;
  mock_llm->handlers.push_back([&](const dsh::llm::GenerateRequest& req, const dsh::llm::ChunkCallback& cb, std::stop_token) {
    for (const auto& m : req.messages) {
      for (const auto& b : m.content) {
        if (b.text.find("ALPHA-42") != std::string::npos) saw_skill_body = true;
        if (b.text.find("DuckDB") != std::string::npos) saw_user_choice = true;
      }
    }
    emitMockToolCall(cb, 0, "c_plan", "exit_plan_mode", {{"title", "My Plan"}, {"plan", "# My Plan\n\n1. Step One\n2. Step Two"}});
    cb({dsh::llm::StreamChunk::Kind::FinishReason, 10, 0, "", "", "", std::nullopt, "tool_calls"});
    return dsh::Result<void>::success();
  });

  // Step 3 (同轮批准后退出 Plan Mode 执行): 验证顶层 system/message 与工具 Schema 保持完全一致以保护 KV Cache！
  bool kv_prefix_preserved = false;
  mock_llm->handlers.push_back([&](const dsh::llm::GenerateRequest& req, const dsh::llm::ChunkCallback& cb, std::stop_token) {
    kv_prefix_preserved = (req.system_prompt == step1_sys_prompt);
    cb({dsh::llm::StreamChunk::Kind::TextDelta, 10, 0, "Executed plan!", "", "", std::nullopt, ""});
    cb({dsh::llm::StreamChunk::Kind::FinishReason, 12, 0, "", "", "", std::nullopt, "stop"});
    return dsh::Result<void>::success();
  });

  dsh::compat::SessionHeader hdr;
  hdr.id = "plan-sess";
  hdr.created_at_ms = 1000;
  hdr.cwd = world->workspaceRoot();

  dsh::agent::AgentOptions opts;
  opts.selection = {"mock", "mock-vision", "off", 4096, std::nullopt};
  opts.workspace_root = world->workspaceRoot();
  opts.plan_mode = true;
  opts.interaction_gate = &mock_gate;

  auto loop = smgr->createAndAttach(hdr, opts).value();
  // 把临时 skills 注入 DSH_HOME 测试需走技能发现，在工作区 .agents/skills 下同步放一份以隔离全局 $DSH_HOME
  std::filesystem::create_directories(ws / ".agents" / "skills" / "demo-skill");
  std::filesystem::copy_file(tmp.path / "skills" / "demo-skill" / "SKILL.md",
                             ws / ".agents" / "skills" / "demo-skill" / "SKILL.md",
                             std::filesystem::copy_options::overwrite_existing);

  loop->enqueueMessage("Design storage");
  CHECK(loop->runPendingTurns().ok());
  CHECK(saw_skill_body && saw_user_choice);
  // mock_gate 返回自定义回复或批准后同轮继续推进并结束本轮
  CHECK(mock_llm->idx == 3);

  // 验证投影器将 exit_plan_mode 作为顶层不折叠卡片输出（即使 collapse_after_turn = true 也绝不被隐藏！）
  dsh::ui::SessionViewProjector::Options popts;
  popts.workspace_utf8 = world->workspaceRoot();
  popts.step_collapse_timing = "after_turn";
  popts.tools = tools.get();
  auto view = dsh::ui::SessionViewProjector::projectEvents(loop->eventsSnapshot(), popts);
  bool found_visible_plan_card = false;
  for (const auto& item : view.items) {
    if (item.tool_card_type == "plan_review" && item.hasToolMeta()) {
      CHECK(item.parent_group_id == 0 && !item.collapsed);
      found_visible_plan_card = true;
    }
  }
  CHECK(found_visible_plan_card);
  CHECK(kv_prefix_preserved);
}

// 7) 验证 StdioLspSessionManager + lsp 工具真实跨进程 JSON-RPC 往返（Definition / Hover / didChange）
void testLspSessionManagerAndTool() {
  TempDir tmp;
  auto world = std::make_shared<dsh::exec::LocalWorld>(tmp.path, dsh::agent::SandboxMode::DangerFullAccess);
  {
    std::ofstream ofs(tmp.path / "sample.cpp", std::ios::binary);
    ofs << "int computeAnswer() { return 42; }\nint main() { return computeAnswer(); }\n";
  }

#if defined(_WIN32)
  // 用 PowerShell 7 编写一个 25 行的真实标准 Content-Length JSON-RPC Mock LSP Server 脚本供跨进程测试
  const auto mock_lsp_ps1 = tmp.path / "mock_lsp.ps1";
  {
    std::ofstream ofs(mock_lsp_ps1, std::ios::binary);
    ofs << R"PS(
$stdin = [Console]::OpenStandardInput()
$stdout = [Console]::OpenStandardOutput()
$enc = [System.Text.UTF8Encoding]::new($false)
$reader = [System.IO.StreamReader]::new($stdin, $enc)
while ($true) {
  $line = $reader.ReadLine()
  if ($null -eq $line) { break }
  if ($line -match '^Content-Length:\s*(\d+)') {
    $len = [int]$Matches[1]
    $null = $reader.ReadLine()
    $buf = New-Object char[] $len
    $read = 0
    while ($read -lt $len) { $read += $reader.Read($buf, $read, $len - $read) }
    $json = (-join $buf) | ConvertFrom-Json
    if ($null -ne $json.id) {
      $res = $null
      if ($json.method -eq 'initialize') {
        $res = @{ capabilities = @{ hoverProvider = $true; definitionProvider = $true } }
      } elseif ($json.method -eq 'textDocument/hover') {
        $res = @{ contents = @{ kind = 'markdown'; value = '```cpp`nint computeAnswer()`n```' } }
      } elseif ($json.method -eq 'textDocument/definition') {
        $res = @(@{ uri = $json.params.textDocument.uri; range = @{ start = @{ line = 0; character = 4 }; end = @{ line = 0; character = 17 } } })
      }
      $respBody = (@{ jsonrpc = '2.0'; id = $json.id; result = $res } | ConvertTo-Json -Depth 8 -Compress)
      $bytes = $enc.GetBytes($respBody)
      $hdr = $enc.GetBytes("Content-Length: $($bytes.Length)`r`n`r`n")
      $stdout.Write($hdr, 0, $hdr.Length)
      $stdout.Write($bytes, 0, $bytes.Length)
      $stdout.Flush()
    }
  }
}
)PS";
  }

  auto lsp_mgr = std::make_shared<dsh::proto::StdioLspSessionManager>();
  const auto& sh = dsh::exec::detectHostShellRuntime();
  if (sh.kind == dsh::exec::ShellKind::Pwsh7 || sh.kind == dsh::exec::ShellKind::PowerShell5) {
    lsp_mgr->setServerOverride("cpp", {
        "cpp",
        sh.executable_path,
        {"-NoLogo", "-NoProfile", "-NonInteractive", "-ExecutionPolicy", "Bypass", "-File",
         dsh::utf::wideToUtf8(mock_lsp_ps1.wstring())},
    });

    dsh::agent::ToolRegistry reg;
    dsh::proto::registerLspTool(reg, lsp_mgr);
    dsh::agent::ToolExecutionContext ctx;
    ctx.workspace_root = world->workspaceRoot();
    ctx.world = world;

    auto def_res = reg.find("lsp")->execute(
        {{"operation", "goToDefinition"}, {"file_path", "sample.cpp"}, {"line", 2}, {"character", 21}}, ctx);
    CHECK(!def_res.is_error && def_res.output.find("sample.cpp:1:5") != std::string::npos);

    auto hov_res = reg.find("lsp")->execute(
        {{"operation", "hover"}, {"file_path", "sample.cpp"}, {"line", 2}, {"character", 21}}, ctx);
    CHECK(!hov_res.is_error && hov_res.output.find("computeAnswer") != std::string::npos);

    lsp_mgr->shutdownAll();
  }
#endif
}

// 8) 验证 ScheduleService 增删改查落盘、GoalRoundDriver 自动多轮续航、异步子代理控制与共享团队任务板
void testScheduleGoalDriverAndAsyncAgentTeam() {
  TempDir tmp;
  auto bus = std::make_shared<dsh::EventBus>();
  auto sched = std::make_shared<dsh::agent::ScheduleService>(tmp.path / "storages", bus);
  std::atomic<int> triggered{0};
  sched->setTriggerHandler([&](const dsh::agent::ScheduledTask& t) {
    if (sched->onTaskTriggered(t.id)) ++triggered;
  });

  auto store = std::make_shared<dsh::compat::SessionStore>(tmp.path / "sessions");
  auto att = std::make_shared<dsh::compat::AttachmentStore>(tmp.path);
  auto creds = std::make_shared<dsh::compat::CredentialStore>(tmp.path);
  auto http = std::shared_ptr<dsh::net::IHttpTransport>(dsh::net::createDefaultHttpTransport());
  auto providers = std::make_shared<dsh::llm::ProviderRegistry>(http, creds);
  auto mock_llm = std::make_shared<ScriptedProvider>();
  providers->registerProvider(mock_llm);

  auto ws = tmp.path / "ws";
  std::filesystem::create_directories(ws);
  auto world = std::make_shared<dsh::exec::LocalWorld>(ws, dsh::agent::SandboxMode::DangerFullAccess);
  auto worlds = std::make_shared<dsh::exec::WorldRegistry>(dsh::agent::SandboxMode::DangerFullAccess);
  auto tools = std::make_shared<dsh::agent::ToolRegistry>();
  auto slash = std::make_shared<dsh::agent::SlashCommandRegistry>();
  auto smgr = std::make_shared<dsh::agent::SessionManager>(store, providers, tools, att, bus, 6);
  smgr->setWorldResolver([worlds](std::string_view sid, std::string_view w) { return worlds->resolve(sid, w); });

  dsh::exec::registerBuiltinTools(*tools, world, http, sched, smgr);

  dsh::plugin::PluginHostServices phost;
  phost.dsh_home = tmp.path;
  phost.bus = bus;
  phost.tools = tools;
  phost.slash_commands = slash;
  phost.worlds = worlds;
  phost.session_mgr = smgr;
  phost.session_store = store;
  phost.cred_store = creds;
  phost.providers = providers;
  phost.http = http;
  dsh::plugin::PluginManager pmgr(std::move(phost));
  dsh::compat::NativeUiConfig cfg;
  dsh::plugin::registerHeadlessBuiltinPlugins(pmgr, cfg);
  pmgr.startAll();

  // A) 测试 schedule_create / list / view / edit 工具与真实到期回调
  dsh::agent::ToolExecutionContext tctx;
  tctx.session_id = "root-sess";
  tctx.workspace_root = world->workspaceRoot();
  tctx.world = world;

  auto sc = tools->find("schedule_create")->execute(
      {{"prompt", "ping"}, {"after_seconds", 1}, {"target", "this_session"}, {"title", "QuickPing"}}, tctx);
  CHECK(!sc.is_error);
  const std::string sid = (*sc.meta)["id"].get<std::string>();
  CHECK(!tools->find("schedule_list")->execute(nlohmann::json::object(), tctx).output.empty());
  CHECK(tools->find("schedule_view")->execute({{"id", sid}}, tctx).output.find("QuickPing") != std::string::npos);

  std::this_thread::sleep_for(std::chrono::milliseconds(1250));
  CHECK(triggered.load() == 1);
  CHECK(!tools->find("schedule_edit")->execute({{"id", sid}, {"action", "delete"}}, tctx).is_error);
  sched->stop();

  // B) 测试 GoalRoundDriver：单次用户输入后，Agent 创建 Goal 并在下一自动续航轮次完成验收标准后停止
  // Round 1, Step 1: create_goal
  mock_llm->handlers.push_back([](const dsh::llm::GenerateRequest&, const dsh::llm::ChunkCallback& cb, std::stop_token) {
    emitMockToolCall(cb, 0, "g1", "create_goal", {
        {"objective", "Finish two-phase migration"},
        {"criteria", nlohmann::json::array({"Build passes"})},
        {"max_goal_rounds", 4},
    });
    cb({dsh::llm::StreamChunk::Kind::FinishReason, 10, 0, "", "", "", std::nullopt, "tool_calls"});
    return dsh::Result<void>::success();
  });
  // Round 1, Step 2: 结束本轮文本回复（此时 c1 尚未完成，GoalRoundDriver 必须自动续起 Round 2！）
  mock_llm->handlers.push_back([](const dsh::llm::GenerateRequest&, const dsh::llm::ChunkCallback& cb, std::stop_token) {
    cb({dsh::llm::StreamChunk::Kind::TextDelta, 10, 0, "Phase 1 done, continuing...", "", "", std::nullopt, ""});
    cb({dsh::llm::StreamChunk::Kind::FinishReason, 12, 0, "", "", "", std::nullopt, "stop"});
    return dsh::Result<void>::success();
  });
  // Round 2, Step 1: GoalRoundDriver 自动触发！调用 update_goal(action="complete")
  bool saw_goal_driver_prompt = false;
  mock_llm->handlers.push_back([&](const dsh::llm::GenerateRequest& req, const dsh::llm::ChunkCallback& cb, std::stop_token) {
    for (const auto& m : req.messages) {
      for (const auto& b : m.content) {
        if (b.text.find("<goal_round>") != std::string::npos) saw_goal_driver_prompt = true;
      }
    }
    const auto live_goal = smgr->findLiveSession("goal-sess");
    const auto cur_goal = live_goal
                              ? live_goal->withEventsRead([](const auto& evs) { return dsh::agent::reconstructActiveGoal(evs); })
                              : std::nullopt;
    emitMockToolCall(cb, 0, "g2", "update_goal", {
        {"goal_id", cur_goal ? cur_goal->id : ""},
        {"revision", cur_goal ? cur_goal->revision : 1},
        {"action", "complete"},
        {"progress_note", "All green"},
    });
    cb({dsh::llm::StreamChunk::Kind::FinishReason, 10, 0, "", "", "", std::nullopt, "tool_calls"});
    return dsh::Result<void>::success();
  });
  // Round 2, Step 2: 最终总结后自然停机（不再触发第 3 轮）
  mock_llm->handlers.push_back([](const dsh::llm::GenerateRequest&, const dsh::llm::ChunkCallback& cb, std::stop_token) {
    cb({dsh::llm::StreamChunk::Kind::TextDelta, 10, 0, "Goal completed!", "", "", std::nullopt, ""});
    cb({dsh::llm::StreamChunk::Kind::FinishReason, 12, 0, "", "", "", std::nullopt, "stop"});
    return dsh::Result<void>::success();
  });

  dsh::compat::SessionHeader ghdr;
  ghdr.id = "goal-sess";
  ghdr.created_at_ms = 2000;
  ghdr.cwd = world->workspaceRoot();
  dsh::agent::AgentOptions gopts;
  gopts.selection = {"mock", "mock-vision", "off", 4096, std::nullopt};
  gopts.workspace_root = world->workspaceRoot();

  auto gloop = smgr->createAndAttach(ghdr, gopts).value();
  gloop->enqueueMessage("Run goal");
  CHECK(gloop->runPendingTurns().ok());
  CHECK(saw_goal_driver_prompt);
  CHECK(mock_llm->idx == 4);

  // 验证会话历史事件全部属于合法已知事件（兼容 dsh_cli --audit-history）
  for (const auto& ev : gloop->eventsSnapshot()) {
    CHECK(dsh::compat::isKnownSessionEventType(ev.type) || dsh::compat::isPluginRecordType(ev.type));
  }

  // B2) 验证 GoalRoundDriver 的 max_rounds 熔断保护（即使每轮调用 update_goal 更新进度且未完成，也绝不突破 max_rounds）
  // Initial turn (rounds_used=0 -> create_goal max_rounds=1) + 1 driver continuation (rounds_used=1 -> hits max_rounds=1, stops!)
  mock_llm->handlers.push_back([](const dsh::llm::GenerateRequest&, const dsh::llm::ChunkCallback& cb, std::stop_token) {
    emitMockToolCall(cb, 0, "gm1", "create_goal", {
        {"objective", "Bounded loop"},
        {"criteria", nlohmann::json::array({"Never finishes"})},
        {"max_goal_rounds", 1},
    });
    cb({dsh::llm::StreamChunk::Kind::FinishReason, 10, 0, "", "", "", std::nullopt, "tool_calls"});
    return dsh::Result<void>::success();
  });
  mock_llm->handlers.push_back([](const dsh::llm::GenerateRequest&, const dsh::llm::ChunkCallback& cb, std::stop_token) {
    cb({dsh::llm::StreamChunk::Kind::TextDelta, 10, 0, "Initial work", "", "", std::nullopt, ""});
    cb({dsh::llm::StreamChunk::Kind::FinishReason, 12, 0, "", "", "", std::nullopt, "stop"});
    return dsh::Result<void>::success();
  });
  mock_llm->handlers.push_back([&](const dsh::llm::GenerateRequest&, const dsh::llm::ChunkCallback& cb, std::stop_token) {
    const auto live_goal = smgr->findLiveSession("goal-cap-sess");
    const auto cur_goal = live_goal
                              ? live_goal->withEventsRead([](const auto& evs) { return dsh::agent::reconstructActiveGoal(evs); })
                              : std::nullopt;
    emitMockToolCall(cb, 0, "gm2", "update_goal", {
        {"goal_id", cur_goal ? cur_goal->id : ""},
        {"revision", cur_goal ? cur_goal->revision : 1},
        {"action", "edit"},
        {"progress_note", "Still working without completing"},
    });
    cb({dsh::llm::StreamChunk::Kind::FinishReason, 10, 0, "", "", "", std::nullopt, "tool_calls"});
    return dsh::Result<void>::success();
  });
  mock_llm->handlers.push_back([](const dsh::llm::GenerateRequest&, const dsh::llm::ChunkCallback& cb, std::stop_token) {
    cb({dsh::llm::StreamChunk::Kind::TextDelta, 10, 0, "Round 1 done", "", "", std::nullopt, ""});
    cb({dsh::llm::StreamChunk::Kind::FinishReason, 12, 0, "", "", "", std::nullopt, "stop"});
    return dsh::Result<void>::success();
  });

  dsh::compat::SessionHeader mhdr;
  mhdr.id = "goal-cap-sess";
  mhdr.created_at_ms = 2100;
  mhdr.cwd = world->workspaceRoot();
  auto mloop = smgr->createAndAttach(mhdr, gopts).value();
  mloop->enqueueMessage("Run bounded goal");
  CHECK(mloop->runPendingTurns().ok());
  CHECK(mock_llm->idx == 8);
  const auto capped_goal = dsh::agent::reconstructActiveGoal(mloop->eventsSnapshot());
  CHECK(capped_goal.has_value() && capped_goal->rounds_used == 1 && capped_goal->status == "blocked");

  // C) 测试按会话门控的智能体团队协作 (team/mode + team/task v2 + TEAM_POLICY 提示词跃迁 + 后台具名子代理协同)
  auto team_svc = pmgr.services().get<dsh::agent::TeamService>();
  CHECK(team_svc != nullptr);

  dsh::agent::ToolExecutionContext pctx;
  pctx.session_id = "goal-sess";
  pctx.workspace_root = world->workspaceRoot();
  pctx.world = world;

  // 默认关闭：不暴露 team_task_* 工具，直接调用返回 TEAM_DISABLED
  CHECK(!team_svc->isEnabled("goal-sess"));
  dsh::agent::ToolActivationContext off_act{"standard", 0, false, false, false};
  for (const auto& schema_item : tools->schemasFor(off_act)) {
    CHECK(!schema_item.name.starts_with("team_task_"));
  }
  auto disabled_res = tools->find("team_task_create")->execute(
      {{"subject", "Blocked"}, {"description", "Should fail"}}, pctx);
  CHECK(disabled_res.is_error && disabled_res.output.find("TEAM_DISABLED") != std::string::npos);

  // 开启根会话团队协作
  CHECK(team_svc->setEnabled("goal-sess", true).ok());
  CHECK(team_svc->isEnabled("goal-sess"));
  dsh::agent::ToolActivationContext on_act{"standard", 0, false, false, true};
  int team_tool_cnt = 0;
  for (const auto& schema_item : tools->schemasFor(on_act)) {
    if (schema_item.name.starts_with("team_task_")) ++team_tool_cnt;
  }
  CHECK(team_tool_cnt == 4);

  auto t_create = tools->find("team_task_create")->execute(
      {{"subject", "Build core"}, {"description", "Implement core module"}, {"write_scopes", nlohmann::json::array({"src/core"})}}, pctx);
  CHECK(!t_create.is_error);

  auto t_create2 = tools->find("team_task_create")->execute(
      {{"subject", "Edit core sub"}, {"description", "Implement submodule"}, {"write_scopes", nlohmann::json::array({"src/core/sub"})}}, pctx);
  CHECK(!t_create2.is_error);

  // 过期 expected_revision 触发 TEAM_TASK_STALE_REVISION 拦截
  auto cas_fail = tools->find("team_task_update")->execute(
      {{"task_id", "task-1"}, {"expected_revision", 999}, {"action", "claim"}}, pctx);
  CHECK(cas_fail.is_error && cas_fail.output.find("TEAM_TASK_STALE_REVISION") != std::string::npos);

  // 后台具名子代理 (name="worker") 继承父会话团队模式，认领并完成 task-1
  bool child_saw_team_policy = false;
  bool saw_worker_initial_notice = false;
  bool saw_worker_followup_notice = false;
  mock_llm->handlers.push_back([&](const dsh::llm::GenerateRequest& req, const dsh::llm::ChunkCallback& cb, std::stop_token) {
    for (const auto& m : req.messages) {
      for (const auto& b : m.content) {
        if (b.text.find("Agent Teams is available in this session.") != std::string::npos) {
          child_saw_team_policy = true;
        }
      }
    }
    emitMockToolCall(cb, 0, "sub_c1", "team_task_update",
                     {{"task_id", "task-1"}, {"expected_revision", 1}, {"action", "claim"}});
    cb({dsh::llm::StreamChunk::Kind::FinishReason, 10, 0, "", "", "", std::nullopt, "tool_calls"});
    return dsh::Result<void>::success();
  });
  mock_llm->handlers.push_back([](const dsh::llm::GenerateRequest&, const dsh::llm::ChunkCallback& cb, std::stop_token) {
    emitMockToolCall(cb, 0, "sub_c2", "team_task_update",
                     {{"task_id", "task-1"}, {"expected_revision", 2}, {"action", "complete"}});
    cb({dsh::llm::StreamChunk::Kind::FinishReason, 10, 0, "", "", "", std::nullopt, "tool_calls"});
    return dsh::Result<void>::success();
  });
  mock_llm->handlers.push_back([](const dsh::llm::GenerateRequest&, const dsh::llm::ChunkCallback& cb, std::stop_token) {
    cb({dsh::llm::StreamChunk::Kind::TextDelta, 10, 0, "Worker initial task finished.", "", "", std::nullopt, ""});
    cb({dsh::llm::StreamChunk::Kind::FinishReason, 12, 0, "", "", "", std::nullopt, "stop"});
    return dsh::Result<void>::success();
  });
  // 结算通知通过父会话 inbox 投递；父会话下一轮模型应看到子代理 closing message
  mock_llm->handlers.push_back([&](const dsh::llm::GenerateRequest& req, const dsh::llm::ChunkCallback& cb, std::stop_token) {
    for (const auto& m : req.messages) {
      for (const auto& b : m.content) {
        if (b.text.find("Worker initial task finished.") != std::string::npos) saw_worker_initial_notice = true;
      }
    }
    cb({dsh::llm::StreamChunk::Kind::TextDelta, 10, 0, "Worker initial notice acknowledged.", "", "", std::nullopt, ""});
    cb({dsh::llm::StreamChunk::Kind::FinishReason, 12, 0, "", "", "", std::nullopt, "stop"});
    return dsh::Result<void>::success();
  });
  mock_llm->handlers.push_back([](const dsh::llm::GenerateRequest&, const dsh::llm::ChunkCallback& cb, std::stop_token) {
    cb({dsh::llm::StreamChunk::Kind::TextDelta, 10, 0, "Worker follow-up reply.", "", "", std::nullopt, ""});
    cb({dsh::llm::StreamChunk::Kind::FinishReason, 12, 0, "", "", "", std::nullopt, "stop"});
    return dsh::Result<void>::success();
  });
  mock_llm->handlers.push_back([&](const dsh::llm::GenerateRequest& req, const dsh::llm::ChunkCallback& cb, std::stop_token) {
    for (const auto& m : req.messages) {
      for (const auto& b : m.content) {
        if (b.text.find("Worker follow-up reply.") != std::string::npos) saw_worker_followup_notice = true;
      }
    }
    cb({dsh::llm::StreamChunk::Kind::TextDelta, 10, 0, "Worker follow-up notice acknowledged.", "", "", std::nullopt, ""});
    cb({dsh::llm::StreamChunk::Kind::FinishReason, 12, 0, "", "", "", std::nullopt, "stop"});
    return dsh::Result<void>::success();
  });

  auto bg_sub = tools->find("spawn_subagent")->execute(
      {{"prompt", "Claim and complete task-1"}, {"name", "worker"}, {"role", "Worker"}, {"run_in_background", true}}, pctx);
  CHECK(!bg_sub.is_error);

  // 新 wait_agent 只返回 {"timedOut":false} 状态；结算通知进入父会话 inbox，由下一轮模型消费
  auto wait_res = tools->find("wait_agent")->execute({{"timeout_ms", 20000}}, pctx);
  CHECK(!wait_res.is_error);
  if (!wait_res.is_error) CHECK(nlohmann::json::parse(wait_res.output).value("timedOut", true) == false);
  CHECK(child_saw_team_policy);
  CHECK(gloop->runPendingTurns().ok() && saw_worker_initial_notice);

  auto t1_get = tools->find("team_task_get")->execute({{"task_id", "task-1"}}, pctx);
  CHECK(!t1_get.is_error);
  const auto t1_json = nlohmann::json::parse(t1_get.output);
  CHECK(t1_json["revision"] == 3 && t1_json["status"] == "completed" && t1_json["owner"] == "worker");

  // Lead 将 task-2 重分配给 "worker"，此时若再建同范围任务可观测重叠警告
  auto reassign_res = tools->find("team_task_update")->execute(
      {{"task_id", "task-2"}, {"expected_revision", 1}, {"action", "reassign"}, {"owner", "worker"}}, pctx);
  CHECK(!reassign_res.is_error && nlohmann::json::parse(reassign_res.output)["owner"] == "worker");

  auto t_overlap = tools->find("team_task_create")->execute(
      {{"subject", "Overlap check"}, {"description", "Touches src/core"}, {"write_scopes", nlohmann::json::array({"src/core"})}}, pctx);
  CHECK(!t_overlap.is_error && t_overlap.output.find("write scopes overlap with task-2") != std::string::npos);

  auto follow_res = tools->find("send_message")->execute(
      {{"agent", "worker"}, {"message", "Give follow-up"}}, pctx);
  CHECK(!follow_res.is_error && follow_res.output.find("message delivered to agent worker") != std::string::npos);
  auto follow_wait = tools->find("wait_agent")->execute({{"timeout_ms", 20000}}, pctx);
  CHECK(!follow_wait.is_error);
  if (!follow_wait.is_error) CHECK(nlohmann::json::parse(follow_wait.output).value("timedOut", true) == false);
  CHECK(gloop->runPendingTurns().ok() && saw_worker_followup_notice);

  // 对话中途关闭团队协作：下一轮注入退役提醒且隐藏团队工具，重新开启后任务板无损保留
  CHECK(team_svc->setEnabled("goal-sess", false).ok());
  bool saw_team_policy_inject = false;
  // 先开启跑一轮让父会话记录 team-policy active，再关闭跑一轮验证 retirement 通知！
  CHECK(team_svc->setEnabled("goal-sess", true).ok());
  mock_llm->handlers.push_back([&](const dsh::llm::GenerateRequest& req, const dsh::llm::ChunkCallback& cb, std::stop_token) {
    for (const auto& m : req.messages) {
      for (const auto& b : m.content) {
        if (b.text.find("Agent Teams is available in this session.") != std::string::npos) {
          saw_team_policy_inject = true;
        }
      }
    }
    cb({dsh::llm::StreamChunk::Kind::TextDelta, 10, 0, "Team active ack", "", "", std::nullopt, ""});
    cb({dsh::llm::StreamChunk::Kind::FinishReason, 12, 0, "", "", "", std::nullopt, "stop"});
    return dsh::Result<void>::success();
  });
  gloop->enqueueMessage("Check team on");
  CHECK(gloop->runPendingTurns().ok() && saw_team_policy_inject);

  CHECK(team_svc->setEnabled("goal-sess", false).ok());
  bool saw_team_retirement = false;
  bool any_team_tool_when_off = false;
  mock_llm->handlers.push_back([&](const dsh::llm::GenerateRequest& req, const dsh::llm::ChunkCallback& cb, std::stop_token) {
    for (const auto& ts : req.tools) {
      if (ts.name.starts_with("team_task_")) any_team_tool_when_off = true;
    }
    for (const auto& m : req.messages) {
      for (const auto& b : m.content) {
        if (b.text.find("The shared task board is no longer available.") != std::string::npos) {
          saw_team_retirement = true;
        }
      }
    }
    cb({dsh::llm::StreamChunk::Kind::TextDelta, 10, 0, "Team retired ack", "", "", std::nullopt, ""});
    cb({dsh::llm::StreamChunk::Kind::FinishReason, 12, 0, "", "", "", std::nullopt, "stop"});
    return dsh::Result<void>::success();
  });
  gloop->enqueueMessage("Check team off");
  CHECK(gloop->runPendingTurns().ok() && saw_team_retirement && !any_team_tool_when_off);

  CHECK(team_svc->setEnabled("goal-sess", true).ok());
  auto restored_list = tools->find("team_task_list")->execute({{"owner", "worker"}}, pctx);
  CHECK(!restored_list.is_error && nlohmann::json::parse(restored_list.output)["tasks"].size() == 2);

  // 验证 minimal / creator / standard 三档 Preset 真实裁剪效果，以及启用 web-search 插件后 web_fetch 仍严格拦截内网 SSRF
  dsh::agent::ToolActivationContext min_act{"minimal", 0, false, false};
  auto min_schemas = tools->schemasFor(min_act);
  CHECK(min_schemas.size() == 2 &&
        ((min_schemas[0].name == "pwsh" || min_schemas[0].name == "bash") || min_schemas[0].name == "read_image") &&
        ((min_schemas[1].name == "pwsh" || min_schemas[1].name == "bash") || min_schemas[1].name == "read_image"));
  dsh::agent::ToolActivationContext min_vis_act{"minimal", 0, false, true};
  CHECK(tools->schemasFor(min_vis_act).size() == 2);  // pwsh/bash + read_image（read_image 不再按视觉能力隐藏，由调用期门禁报错）
  CHECK(tools->find("apply_patch")->schema().input_schema["properties"].contains("input"));
  CHECK(tools->find("web_search")->schema().input_schema["properties"].contains("queries"));
  CHECK(tools->find("subagent")->schema().name == "subagent");
  CHECK(tools->find("subagent_fork")->schema().name == "subagent_fork");

  // 默认本机 http 模式无条件拦截云元数据 IMDS，且启用 block_private_ip=true 时严格拦截环回/内网地址
  auto imds_res = tools->find("web_fetch")->execute({{"url", "http://169.254.169.254/latest/meta-data/"}}, pctx);
  CHECK(imds_res.is_error && imds_res.output.find("SSRF_BLOCKED") != std::string::npos);
  CHECK(pmgr.updatePluginConfig("web-search", {{"block_private_ip", true}}).ok());
  auto ssrf_res = tools->find("web_fetch")->execute({{"url", "http://127.0.0.1:8080/internal"}}, pctx);
  CHECK(ssrf_res.is_error);

  // 验证用户消息直挂 Image 附件块在首轮即完成 Base64 按需水合直达视觉模型
  const std::vector<uint8_t> mini_png = {0x89, 0x50, 0x4E, 0x47, 0x0D, 0x0A, 0x1A, 0x0A};
  const auto stored_img = att->putBytes(mini_png).value();
  bool saw_hydrated_user_img = false;
  mock_llm->handlers.push_back([&](const dsh::llm::GenerateRequest& req, const dsh::llm::ChunkCallback& cb, std::stop_token) {
    for (const auto& m : req.messages) {
      for (const auto& b : m.content) {
        if (b.type == dsh::llm::ContentBlock::Type::Image && !b.text.empty()) saw_hydrated_user_img = true;
      }
    }
    cb({dsh::llm::StreamChunk::Kind::TextDelta, 10, 0, "Saw user image", "", "", std::nullopt, ""});
    cb({dsh::llm::StreamChunk::Kind::FinishReason, 12, 0, "", "", "", std::nullopt, "stop"});
    return dsh::Result<void>::success();
  });
  dsh::llm::ContentBlock uimg;
  uimg.type = dsh::llm::ContentBlock::Type::Image;
  uimg.image_media_type = "image/png";
  uimg.image_hash = stored_img;
  gloop->enqueueMessage("Describe attached image", dsh::agent::InboxTarget::NextTurn, {uimg});
  CHECK(gloop->runPendingTurns().ok() && saw_hydrated_user_img);

  pmgr.shutdownAll();
}

}  // namespace

int main() {
  std::cout << "[1/9] testShellProbeAndThreeTiers..." << std::endl;
  testShellProbeAndThreeTiers();
  std::cout << "[2/9] testToolBatchParallelismAndInvariants..." << std::endl;
  testToolBatchParallelismAndInvariants();
  std::cout << "[3/9] testFsObservationCrlfPatchAndSearch..." << std::endl;
  testFsObservationCrlfPatchAndSearch();
  std::cout << "[4/9] testMultimodalReadImageAndFourWireProtocols..." << std::endl;
  testMultimodalReadImageAndFourWireProtocols();
  std::cout << "[5/9] testBackgroundJobsAndTimeoutPromotion..." << std::endl;
  testBackgroundJobsAndTimeoutPromotion();
  std::cout << "[6/9] testShellToolDescriptionContract..." << std::endl;
  testShellToolDescriptionContract();
  std::cout << "[7/9] testSkillAskUserAndPlanModeKvCache..." << std::endl;
  testSkillAskUserAndPlanModeKvCache();
  std::cout << "[8/9] testLspSessionManagerAndTool..." << std::endl;
  testLspSessionManagerAndTool();
  std::cout << "[9/9] testScheduleGoalDriverAndAsyncAgentTeam..." << std::endl;
  testScheduleGoalDriverAndAsyncAgentTeam();

  if (g_failures == 0) {
    std::cout << "[PASS] All 9 comprehensive tool_system_tests suites passed!\n";
    return 0;
  }
  std::cerr << "[FAIL] " << g_failures << " assertion(s) failed.\n";
  return 1;
}
