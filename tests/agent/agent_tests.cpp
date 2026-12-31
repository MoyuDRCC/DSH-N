#include "agent/agent_hooks.h"
#include "agent/agent_loop.h"
#include "agent/workspace/workspace_registry.h"
#include "compat/storage_json.h"
#include "compat/locks.h"
#include <sstream>
#include <cstdlib>
#include "agent/context_gov.h"
#include "agent/session_manager.h"
#include "agent/multi/subagent.h"
#include "agent/session_repair.h"
#include "agent/surface.h"
#include "agent/system_prompt.h"
#include "agent/token_meter.h"
#include "base/crypto.h"
#include "base/utf.h"
#include "llm/output_cap.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

namespace agent = dsh::agent;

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
  dsh::llm::RetryPolicy retry_policy;
  bool report_attempt_started = true;

  dsh::llm::RetryPolicy retryPolicy() const override { return retry_policy; }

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
    if (report_attempt_started && req.on_attempt_started) req.on_attempt_started();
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

// 记录 AgentLoop 每步下发的会话环境附加可写根；其余文件/进程能力由真实 LocalWorld 测试覆盖。
class RecordingEnvironmentWorld final : public dsh::agent::IExecutionWorld {
public:
  std::string root;
  std::vector<std::string> roots;
  dsh::agent::SandboxMode mode_ = dsh::agent::SandboxMode::WorkspaceWrite;

  explicit RecordingEnvironmentWorld(std::string r, dsh::agent::SandboxMode m) : root(std::move(r)), mode_(m) {}
  std::string worldId() const override { return "local"; }
  std::string workspaceRoot() const override { return root; }
  dsh::agent::SandboxMode sandboxMode() const override { return mode_; }
  void setSandboxMode(dsh::agent::SandboxMode m) override { mode_ = m; }
  void setSessionEnvironmentWritableRoots(const std::vector<std::string>& r) override { roots = r; }
  dsh::Result<std::filesystem::path> resolveWorkspacePath(std::string_view raw, bool) const override {
    return std::filesystem::path(dsh::utf::utf8ToWide(raw));
  }
  dsh::Result<dsh::agent::FsReadResult> readFile(const dsh::agent::FsReadRequest&) override {
    return dsh::Error::make(dsh::ErrorDomain::Tool, "UNSUPPORTED", "test stub");
  }
  dsh::Result<std::string> writeFile(const dsh::agent::FsWriteRequest&) override {
    return dsh::Error::make(dsh::ErrorDomain::Tool, "UNSUPPORTED", "test stub");
  }
  dsh::Result<dsh::agent::FsEditResult> editFile(const dsh::agent::FsEditRequest&) override {
    return dsh::Error::make(dsh::ErrorDomain::Tool, "UNSUPPORTED", "test stub");
  }
  dsh::Result<std::vector<dsh::agent::DirEntry>> listDir(std::string_view) override {
    return dsh::Error::make(dsh::ErrorDomain::Tool, "UNSUPPORTED", "test stub");
  }
  dsh::Result<std::vector<dsh::agent::SearchMatch>> searchFiles(const dsh::agent::SearchRequest&, std::stop_token) override {
    return dsh::Error::make(dsh::ErrorDomain::Tool, "UNSUPPORTED", "test stub");
  }
  dsh::Result<dsh::agent::ProcessResult> runCommand(const dsh::agent::ProcessRequest&, std::stop_token) override {
    return dsh::Error::make(dsh::ErrorDomain::Tool, "UNSUPPORTED", "test stub");
  }
  dsh::Result<std::string> gitDiff(std::string_view, std::stop_token) override {
    return dsh::Error::make(dsh::ErrorDomain::Tool, "UNSUPPORTED", "test stub");
  }
};

std::string promptTextOfRequest(const dsh::llm::GenerateRequest& req) {
  std::string text;
  for (const auto& message : req.messages) {
    for (const auto& block : message.content) text += block.text + "\n";
  }
  return text;
}

void pushEnvironmentReply(const std::shared_ptr<MockProvider>& mock,
                          std::function<void(const dsh::llm::GenerateRequest&)> inspect = {}) {
  mock->steps.push_back([inspect](const dsh::llm::GenerateRequest& req, const dsh::llm::ChunkCallback& cb,
                                  std::stop_token) {
    if (inspect) inspect(req);
    cb({dsh::llm::StreamChunk::Kind::TextDelta, 100, 0, "done", "", "", std::nullopt, ""});
    cb({dsh::llm::StreamChunk::Kind::FinishReason, 110, 0, "", "", "", std::nullopt, "stop"});
    return dsh::Result<void>::success();
  });
}

void testEnvironmentChangeFollowAndDirectoryAuthorization() {
  TempDir tmp;
  const auto u8 = [](const std::filesystem::path& p) { return dsh::utf::wideToUtf8(p.wstring()); };
  const auto mainDir = tmp.path / "main";
  const auto extraA = tmp.path / "extra-a";
  const auto extraB = tmp.path / "extra-b";
  std::filesystem::create_directories(mainDir / "child");
  std::filesystem::create_directories(extraA);
  std::filesystem::create_directories(extraB / "child");
  auto registry = std::make_shared<dsh::llm::ProviderRegistry>(dsh::net::createDefaultHttpTransport(),
      std::make_shared<dsh::compat::CredentialStore>(tmp.path));
  auto tools = std::make_shared<dsh::agent::ToolRegistry>();
  auto reg = std::make_shared<agent::WorkspaceRegistry>(tmp.path);
  CHECK(reg->open().ok());
  auto ws = reg->create(u8(mainDir), "Env Workspace");
  CHECK(ws.ok());
  if (!ws.ok()) return;
  const std::string envId = ws.value().default_environment_id;
  auto updated = reg->updateEnvironment(envId, {{"dir", u8(mainDir)}, {"dir", u8(extraA)},
                                                  {"dir", u8(mainDir / "child")}, {"dir", u8(extraB)},
                                                  {"dir", u8(extraB / "child")}});
  CHECK(updated.ok());
  CHECK(reg->attachSession(ws.value().id, "env-owned").ok());

  auto store = std::make_shared<dsh::compat::SessionStore>(tmp.path / "sessions");
  auto attachments = std::make_shared<dsh::compat::AttachmentStore>(tmp.path);
  auto bus = std::make_shared<dsh::EventBus>();
  auto makeLoop = [&](const std::string& id, std::function<void(dsh::compat::SessionHeader&)> edit,
                      std::shared_ptr<RecordingEnvironmentWorld> world,
                      const std::string& mode = "workspace-write",
                      std::function<void(dsh::agent::AgentOptions&, const std::filesystem::path&)> configure = {}) {
    auto mock = std::make_shared<MockProvider>();
    registry->registerProvider(mock);
    dsh::compat::SessionHeader header;
    header.id = id;
    header.created_at_ms = 1000;
    header.cwd = u8(mainDir);
    if (edit) edit(header);
    auto created = store->createSession(header);
    CHECK(created.ok());
    if (!created.ok()) return std::pair<std::shared_ptr<MockProvider>, std::unique_ptr<agent::AgentLoop>>(mock, nullptr);
    dsh::agent::AgentOptions opts;
    opts.selection = {"mock", "mock-1", "off", 4096, std::nullopt};
    opts.workspace_root = u8(mainDir);
    opts.workspace_registry = reg;
    opts.world = world;
    if (configure) configure(opts, created.value().logPath());
    opts.permission_preset = mode;
    opts.sandbox_mode = mode == "read-only" ? dsh::agent::SandboxMode::ReadOnly : dsh::agent::SandboxMode::WorkspaceWrite;
    auto loop = std::make_unique<agent::AgentLoop>(std::move(created.value()), std::vector<dsh::compat::SessionEvent>{},
                                                   registry, tools, attachments, bus, opts);
    return std::make_pair(mock, std::move(loop));
  };
  const auto canonical = [&](const std::filesystem::path& p) {
    std::error_code ec; auto c = std::filesystem::weakly_canonical(p, ec);
    std::wstring ws = c.generic_wstring();
#if defined(_WIN32)
    if (ws.rfind(L"\\\\?\\UNC\\", 0) == 0) ws = L"\\\\" + ws.substr(8);
    else if (ws.rfind(L"\\\\?\\", 0) == 0) ws = ws.substr(4);
#endif
    return dsh::utf::wideToUtf8(ws);
  };
  const std::string expectedLine = "Other directories of this session: " + nlohmann::json::array({u8(extraA), u8(extraB)}).dump() + ".";

  auto world1 = std::make_shared<RecordingEnvironmentWorld>(u8(mainDir), dsh::agent::SandboxMode::WorkspaceWrite);
  auto [mock1, loop1] = makeLoop("env-owned", {}, world1);
  CHECK(loop1 != nullptr);
  if (!loop1) return;
  // 事件载荷约束：只允许非空 id；不得夹带资源数组/path；非 ignorable，普通信封字段保留。
  CHECK(!loop1->appendDomainEvent("environment/change", {{"id", "x"}, {"path", u8(extraA)}}).ok());
  CHECK(!loop1->appendDomainEvent("environment/change", {{"id", "x"}, {"resources", nlohmann::json::array({u8(extraA)})}}).ok());
  CHECK(!loop1->appendDomainEvent("environment/change", {{"id", ""}}).ok());
  CHECK(loop1->appendDomainEvent("environment/change", {{"id", "x"}}).ok());
  {
    auto ev = loop1->eventsSnapshot().back();
    auto serialized = dsh::compat::SessionStore::serializeEvent(ev);
    CHECK(!serialized.contains("ignorable") && ev.data.size() == 1 && ev.data["id"] == "x");
    auto reparsed = dsh::compat::SessionStore::parseEventLine(serialized.dump(), 4);
    CHECK(reparsed.ok() && reparsed.value().data.value("id", "") == "x");
    auto badSerialized = serialized;
    badSerialized["ignorable"] = true;
    CHECK(!dsh::compat::SessionStore::parseEventLine(badSerialized.dump(), 4).ok());
    ev.ignorable = true;
    CHECK(!dsh::agent::validateV4Lifecycle({ev}).ok());
  }
  // 使用新日志验证首次写入；上面追加的测试事件不能留在正式会话里。
  auto [mock2, loop2] = makeLoop("env-owned-fresh", {}, world1);
  CHECK(loop2 != nullptr);
  if (!loop2) return;
  CHECK(reg->attachSession(ws.value().id, "env-owned-fresh").ok());
  // 上面 makeLoop 已创建会话，需将归属绑定到同一 id；旧会话未绑定不影响本会话 write 点。
  auto freshLoop = std::move(loop2);
  world1->roots.clear();
  std::string captured1;
  pushEnvironmentReply(mock2, [&](const dsh::llm::GenerateRequest& req) { captured1 = promptTextOfRequest(req); });
  freshLoop->enqueueMessage("hello environment");
  CHECK(freshLoop->runPendingTurns().ok());
  {
    const auto evs = freshLoop->eventsSnapshot();
    int envCount = 0, turnIdx = -1, envIdx = -1, stepIdx = -1;
    for (size_t i = 0; i < evs.size(); ++i) {
      if (evs[i].type == "environment/change") {
        ++envCount; envIdx = static_cast<int>(i);
        CHECK(evs[i].data.is_object() && evs[i].data.size() == 1 && evs[i].data["id"] == envId && !evs[i].ignorable);
      }
      if (evs[i].type == "turn/start" && turnIdx < 0) turnIdx = static_cast<int>(i);
      if (evs[i].type == "step/start" && stepIdx < 0) stepIdx = static_cast<int>(i);
    }
    CHECK(envCount == 1 && turnIdx >= 0 && turnIdx < envIdx && envIdx < stepIdx);
    CHECK(dsh::agent::validateV4Lifecycle(evs).ok());
    const auto serializedLog = dsh::compat::SessionStore::serializeEvent(evs[envIdx]).dump();
    CHECK(serializedLog.find("\"ignorable\"") == std::string::npos);
  }
  CHECK(world1->roots.size() == 2 && world1->roots[0] == canonical(extraA) && world1->roots[1] == canonical(extraB));
  CHECK(captured1.find(expectedLine) != std::string::npos);
  CHECK(captured1.find("hello environment") != std::string::npos);

  // 已有事件永不覆盖：即使会话改归属到另一个默认环境，下一轮仍跟随原 id 和原目录。
  const auto main2 = tmp.path / "main2"; const auto extra2 = tmp.path / "extra-2";
  std::filesystem::create_directories(main2); std::filesystem::create_directories(extra2);
  auto ws2 = reg->create(u8(main2), "Other Workspace"); CHECK(ws2.ok());
  if (ws2.ok()) {
    CHECK(reg->updateEnvironment(ws2.value().default_environment_id, {{"dir", u8(main2)}, {"dir", u8(extra2)}}).ok());
    CHECK(reg->detachSession(ws.value().id, "env-owned-fresh").ok());
    CHECK(reg->attachSession(ws2.value().id, "env-owned-fresh").ok());
    pushEnvironmentReply(mock2);
    freshLoop->enqueueMessage("second turn");
    CHECK(freshLoop->runPendingTurns().ok());
    const auto evs = freshLoop->eventsSnapshot();
    int envCount = 0; for (const auto& ev : evs) if (ev.type == "environment/change") ++envCount;
    CHECK(envCount == 1);
    CHECK(world1->roots.size() == 2 && world1->roots[0] == canonical(extraA));
  }

  // 未归属会话不写事件、不授权、无提示；后来加入 workspace 才在下轮写入当前默认环境。
  auto world2 = std::make_shared<RecordingEnvironmentWorld>(u8(mainDir), dsh::agent::SandboxMode::WorkspaceWrite);
  auto [mockUnowned, unowned] = makeLoop("env-unowned", {}, world2);
  CHECK(unowned != nullptr);
  if (unowned) {
    std::string promptUnowned;
    pushEnvironmentReply(mockUnowned, [&](const dsh::llm::GenerateRequest& req) { promptUnowned = promptTextOfRequest(req); });
    unowned->enqueueMessage("no owner yet");
    CHECK(unowned->runPendingTurns().ok());
    int envCount = 0; for (const auto& ev : unowned->eventsSnapshot()) if (ev.type == "environment/change") ++envCount;
    CHECK(envCount == 0 && world2->roots.empty());
    CHECK(promptUnowned.find("Other directories of this session:") == std::string::npos);
    if (ws2.ok()) {
      CHECK(reg->attachSession(ws2.value().id, "env-unowned").ok());
      std::string promptOwned;
      pushEnvironmentReply(mockUnowned, [&](const dsh::llm::GenerateRequest& req) { promptOwned = promptTextOfRequest(req); });
      unowned->enqueueMessage("now owned");
      CHECK(unowned->runPendingTurns().ok());
      const auto evs = unowned->eventsSnapshot();
      bool saw = false; for (const auto& ev : evs) if (ev.type == "environment/change" && ev.data.value("id", "") == ws2.value().default_environment_id) saw = true;
      // 会话原 cwd 不在该环境内：加入 workspace 后获得该环境全部目录（含默认主目录），不退回到自身 cwd 之外猜路径。
      CHECK(saw && world2->roots.size() == 2 && world2->roots[0] == canonical(main2) && world2->roots[1] == canonical(extra2));
      CHECK(promptOwned.find("Other directories of this session: " + nlohmann::json::array({u8(main2), u8(extra2)}).dump() + ".") != std::string::npos);
    }
  }

  // 无事件/环境已删除都不回退到工作区外扩目录；只读模式只保留候选不授权写，仍告知已注册目录（上游语义）。
  auto world3 = std::make_shared<RecordingEnvironmentWorld>(u8(mainDir), dsh::agent::SandboxMode::WorkspaceWrite);
  auto [mockMissing, missing] = makeLoop("env-missing", {}, world3);
  CHECK(missing != nullptr);
  if (missing) {
    if (ws2.ok()) {
      // 用已创建但未归属的会话注入不存在的环境记录。
      CHECK(missing->appendDomainEvent("environment/change", {{"id", "deleted-env-id"}}).ok());
      CHECK(ws2.ok());
      std::string promptMissing;
      pushEnvironmentReply(mockMissing, [&](const dsh::llm::GenerateRequest& req) { promptMissing = promptTextOfRequest(req); });
      missing->enqueueMessage("missing env");
      CHECK(missing->runPendingTurns().ok());
      int envCount = 0; for (const auto& ev : missing->eventsSnapshot()) if (ev.type == "environment/change") ++envCount;
      CHECK(envCount == 1 && world3->roots.empty());
      CHECK(promptMissing.find("Other directories of this session:") == std::string::npos);
    }
  }
  auto worldRO = std::make_shared<RecordingEnvironmentWorld>(u8(mainDir), dsh::agent::SandboxMode::ReadOnly);
  auto [mockRO, roLoop] = makeLoop("env-ro", {}, worldRO, "read-only");
  CHECK(roLoop != nullptr);
  if (roLoop) {
    CHECK(reg->attachSession(ws.value().id, "env-ro").ok());
    std::string promptRO;
    pushEnvironmentReply(mockRO, [&](const dsh::llm::GenerateRequest& req) { promptRO = promptTextOfRequest(req); });
    roLoop->enqueueMessage("read only");
    CHECK(roLoop->runPendingTurns().ok());
    CHECK(worldRO->roots.size() == 2);
    CHECK(worldRO->mode_ == dsh::agent::SandboxMode::ReadOnly);
    CHECK(promptRO.find("Other directories of this session:") != std::string::npos);
  }

  // 环境记录写入失败必须终止本轮且不授予目录；不得留下未落盘的环境记录。
  {
    auto worldFail = std::make_shared<RecordingEnvironmentWorld>(u8(mainDir), dsh::agent::SandboxMode::WorkspaceWrite);
    std::filesystem::path fail_log_path;
    std::filesystem::path fail_log_backup;
    std::function<void()> before_env_write;
    auto [mockFail, failLoop] = makeLoop(
        "env-write-fails", {}, worldFail, "workspace-write",
        [&](dsh::agent::AgentOptions& opts, const std::filesystem::path& log_path) {
          fail_log_path = log_path;
          opts.world.reset();
          opts.world_resolver = [&](std::string_view, std::string_view) -> std::shared_ptr<dsh::agent::IExecutionWorld> {
            if (before_env_write) {
              auto fn = std::move(before_env_write);
              before_env_write = {};
              fn();
            }
            return worldFail;
          };
        });
    CHECK(failLoop != nullptr);
    if (failLoop) {
      CHECK(reg->attachSession(ws.value().id, "env-write-fails").ok());
      fail_log_backup = fail_log_path;
      fail_log_backup += ".blocked";
      before_env_write = [&]() {
        std::error_code ec;
        // 用同名目录占位模拟日志追加打开失败（Windows 只读属性不阻止追加打开）
        std::filesystem::rename(fail_log_path, fail_log_backup, ec);
        CHECK(!ec);
        std::filesystem::create_directory(fail_log_path, ec);
        CHECK(!ec);
      };
      failLoop->enqueueMessage("environment write fails");
      auto failed = failLoop->runPendingTurns();
      CHECK(!failed.ok());
      if (!failed.ok()) {
        CHECK(failed.error().code == "APPEND_OPEN_FAILED" || failed.error().code == "APPEND_WRITE_FAILED");
      }
      CHECK(worldFail->roots.empty());
      int envCount = 0;
      for (const auto& ev : failLoop->eventsSnapshot()) if (ev.type == "environment/change") ++envCount;
      CHECK(envCount == 0);
      std::error_code ec;
      std::filesystem::remove(fail_log_path, ec);
      CHECK(!ec);
      std::filesystem::rename(fail_log_backup, fail_log_path, ec);
      CHECK(!ec);
    }
  }
}

void testSubagentCreatorEnvironmentIsLive() {
  TempDir tmp;
  const auto u8 = [](const std::filesystem::path& p) { return dsh::utf::wideToUtf8(p.wstring()); };
  const auto mainDir = tmp.path / "main";
  const auto extraDir = tmp.path / "extra";
  std::filesystem::create_directories(mainDir);
  std::filesystem::create_directories(extraDir);
  auto reg = std::make_shared<agent::WorkspaceRegistry>(tmp.path);
  CHECK(reg->open().ok());
  auto ws = reg->create(u8(mainDir), "Live Parent Workspace");
  CHECK(ws.ok());
  if (!ws.ok()) return;
  CHECK(reg->updateEnvironment(ws.value().default_environment_id,
                               {{"dir", u8(mainDir)}, {"dir", u8(extraDir)}}).ok());
  const std::string envId = ws.value().default_environment_id;

  auto store = std::make_shared<dsh::compat::SessionStore>(tmp.path / "sessions");
  auto att = std::make_shared<dsh::compat::AttachmentStore>(tmp.path);
  auto bus = std::make_shared<dsh::EventBus>();
  auto providers = std::make_shared<dsh::llm::ProviderRegistry>(
      dsh::net::createDefaultHttpTransport(), std::make_shared<dsh::compat::CredentialStore>(tmp.path));
  auto mock = std::make_shared<MockProvider>();
  providers->registerProvider(mock);
  auto tools = std::make_shared<dsh::agent::ToolRegistry>();
  auto mgr = std::make_shared<agent::SessionManager>(store, providers, tools, att, bus, 8);
  auto world = std::make_shared<RecordingEnvironmentWorld>(u8(mainDir), dsh::agent::SandboxMode::WorkspaceWrite);

  dsh::compat::SessionHeader parentHeader;
  parentHeader.id = "live-parent";
  parentHeader.created_at_ms = 1000;
  parentHeader.cwd = u8(mainDir);
  agent::AgentOptions parentOpts;
  parentOpts.selection = {"mock", "mock-1", "off", 4096, std::nullopt};
  parentOpts.workspace_root = u8(mainDir);
  parentOpts.workspace_registry = reg;
  parentOpts.world = world;
  parentOpts.permission_preset = "workspace-write";
  parentOpts.sandbox_mode = dsh::agent::SandboxMode::WorkspaceWrite;
  auto parentRes = mgr->createAndAttach(parentHeader, parentOpts);
  CHECK(parentRes.ok());
  if (!parentRes.ok()) return;
  auto parent = parentRes.value();
  agent::SubagentCoordinator coord(mgr, 2);

  // 父尚未归属/写环境：子首轮不继承任何快照；父稍后 attach 并写 env 后，子下一轮 live 继承。
  auto child1Res = coord.spawnChild(parent->sessionHeader(), parent->options());
  CHECK(child1Res.ok());
  if (!child1Res.ok()) return;
  auto child1 = child1Res.value();
  pushEnvironmentReply(mock);
  child1->enqueueMessage("child before parent env");
  CHECK(child1->runPendingTurns().ok());
  CHECK(child1->currentEnvironmentId().empty());
  CHECK(reg->attachSession(ws.value().id, parent->sessionId()).ok());
  pushEnvironmentReply(mock);
  parent->enqueueMessage("parent writes env");
  CHECK(parent->runPendingTurns().ok());
  CHECK(parent->currentEnvironmentId() == envId);
  pushEnvironmentReply(mock);
  child1->enqueueMessage("child after parent env");
  CHECK(child1->runPendingTurns().ok());
  CHECK(child1->currentEnvironmentId() == envId);
  int child1EnvCount = 0;
  for (const auto& ev : child1->eventsSnapshot()) if (ev.type == "environment/change") ++child1EnvCount;
  CHECK(child1EnvCount == 1 && world->roots.size() == 1);

  // 父仍活跃时创建第二个子代理，随后 dispose 父；子第一轮不能按创建时冻结的旧快照继承。
  auto child2Res = coord.spawnChild(parent->sessionHeader(), parent->options());
  CHECK(child2Res.ok());
  if (!child2Res.ok()) return;
  auto child2 = child2Res.value();
  auto* parentRaw = parent.get();
  parent.reset();
  parentRes.value().reset();
  mgr->releaseSettledSubagent(parentHeader.id, parentRaw);
  CHECK(mgr->findLiveSession(parentHeader.id) == nullptr);
  pushEnvironmentReply(mock);
  child2->enqueueMessage("child after creator disposed");
  CHECK(child2->runPendingTurns().ok());
  CHECK(child2->currentEnvironmentId().empty());
  CHECK(world->roots.empty());
}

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

  // 追加失败关闭写句柄后，下一轮挂载必须摘除失效实例并重开写句柄，而不是复用死句柄。
  dsh::compat::SessionHeader retry_hdr;
  retry_hdr.id = "closed-handle-retry";
  retry_hdr.created_at_ms = 2000;
  dsh::agent::AgentOptions retry_opts;
  auto retry_created = mgr.createAndAttach(retry_hdr, retry_opts);
  CHECK(retry_created.ok());
  if (retry_created.ok()) {
    // 移走结果中的唯一持有引用，模拟调用方释放旧实例后下一轮重挂载
    auto dead_loop = std::move(retry_created.value());
    CHECK(dead_loop->writeHandleValid() && mgr.findLiveSession(retry_hdr.id) == dead_loop);
    const auto log_path = dead_loop->logPath();
    std::filesystem::permissions(log_path, std::filesystem::perms::owner_read,
                                 std::filesystem::perm_options::replace);
    auto failed = dead_loop->appendDomainEvent("environment/change", nlohmann::json{{"id", "env-retry"}});
    std::filesystem::permissions(log_path, std::filesystem::perms::owner_all,
                                 std::filesystem::perm_options::replace);
    CHECK(!failed.ok());
    CHECK(!dead_loop->writeHandleValid());
    CHECK(mgr.findLiveSession(retry_hdr.id) == nullptr);
    dead_loop.reset();
    auto reattached = mgr.attachForWrite(log_path, retry_opts);
    CHECK(reattached.ok());
    if (reattached.ok()) {
      CHECK(reattached.value()->writeHandleValid());
      CHECK(reattached.value()->currentEnvironmentId().empty());
      auto written = reattached.value()->appendDomainEvent("environment/change", nlohmann::json{{"id", "env-retry"}});
      CHECK(written.ok());
      CHECK(reattached.value()->currentEnvironmentId() == "env-retry");
      CHECK(mgr.findLiveSession(retry_hdr.id) == reattached.value());
    }
  }
}

void testSessionCreatedNoticeCreatorWorkspace() {
  TempDir tmp;
  auto store = std::make_shared<dsh::compat::SessionStore>(tmp.path / "sessions");
  auto att = std::make_shared<dsh::compat::AttachmentStore>(tmp.path);
  auto bus = std::make_shared<dsh::EventBus>();
  auto creds = std::make_shared<dsh::compat::CredentialStore>(tmp.path);
  auto providers = std::make_shared<dsh::llm::ProviderRegistry>(dsh::net::createDefaultHttpTransport(), creds);
  auto tools = std::make_shared<dsh::agent::ToolRegistry>();
  dsh::agent::SessionManager mgr(store, providers, tools, att, bus, 4);
  std::vector<dsh::agent::SessionCreatedNotice> notices;
  auto sub = bus->subscribe<dsh::agent::SessionCreatedNotice>([&](const dsh::agent::SessionCreatedNotice& ev) { notices.push_back(ev); });
  dsh::compat::SessionHeader ui_h; ui_h.id = "notice-ui-root"; ui_h.created_at_ms = 1001;
  ui_h.cwd = dsh::utf::wideToUtf8((tmp.path / "ui-a").wstring());
  dsh::agent::AgentOptions ui_opts; ui_opts.creator_workspace_id = "ws-ui-A";
  auto ui_created = mgr.createAndAttach(ui_h, ui_opts); CHECK(ui_created.ok());
  CHECK(notices.size() == 1 && notices.back().session_id == "notice-ui-root");
  CHECK(!notices.back().is_subagent && notices.back().creator_workspace_id == "ws-ui-A");
  // ScheduleService/插件/后台创建的根会话不显式声明 creator：通知 workspaceId 必须为空，宿主不得拿 active workspace 误归属。
  dsh::compat::SessionHeader bg_h; bg_h.id = "notice-bg-root"; bg_h.created_at_ms = 1002;
  bg_h.cwd = dsh::utf::wideToUtf8((tmp.path / "backend-b").wstring());
  dsh::agent::AgentOptions bg_opts;
  auto bg_created = mgr.createAndAttach(bg_h, bg_opts); CHECK(bg_created.ok());
  CHECK(notices.size() == 2 && notices.back().session_id == "notice-bg-root");
  CHECK(!notices.back().is_subagent && notices.back().creator_workspace_id.empty());
  sub.reset();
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
  {
    const auto step_prefix = agent::completedStepPrefixCount(evs);
    CHECK(step_prefix.has_value() && *step_prefix == completed_len + 1);
  }
  {
    CHECK(!agent::completedStepPrefixCount({}).has_value());
    std::vector<compat::SessionEvent> ev0 = {{"turn/start", 0, 0, {}}};
    auto p0 = agent::completedStepPrefixCount(ev0);
    CHECK(p0.has_value() && *p0 == 1);
    std::vector<compat::SessionEvent> ev1 = {
        {"turn/start", 0, 0, {}}, {"step/start", 1, 0, {}}, {"step/end", 2, 0, {}}};
    auto p1 = agent::completedStepPrefixCount(ev1);
    CHECK(p1.has_value() && *p1 == 3);
    ev1.push_back({"step/start", 3, 0, {}});
    auto p2 = agent::completedStepPrefixCount(ev1);
    CHECK(p2.has_value() && *p2 == 3);  // 当前活动 step/start 及其 tool batch 不继承
    ev1.push_back({"turn/end", 4, 0, {}});
    auto p3 = agent::completedStepPrefixCount(ev1);
    CHECK(p3.has_value() && *p3 == 5);
  }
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
    CHECK(defaults.compaction.threshold_ratio == 0.9 && defaults.headroom_tokens == 32768 &&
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
    CHECK(invalid_cfg.headroom_tokens == 32768 && invalid_cfg.summary_max_tokens == 65536);
    CHECK(invalid_cfg.compaction_model_policies.empty() && invalid_cfg.compaction.threshold_ratio == 0.9 &&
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
  auto collectToolErrorCodes = [&](size_t from) {
    std::vector<std::string> codes;
    const auto evs = loop.eventsSnapshot();
    for (size_t i = from; i < evs.size(); ++i) {
      if (evs[i].type == "tool/result" && evs[i].data.contains("error") && evs[i].data["error"].is_object()) {
        codes.push_back(evs[i].data["error"].value("code", ""));
      }
    }
    return codes;
  };

  // 1) auto 模式未挂载 auto-review 插件时严格 fail-closed：整批拒绝且不退回人工审批
  size_t mark = loop.eventsSnapshot().size();
  loop.enqueueMessage("run safe");
  CHECK(loop.runPendingTurns().ok());
  CHECK(approval_asks == 0);
  CHECK((collectToolErrorCodes(mark) == std::vector<std::string>{"AUTO_PRESET_UNAVAILABLE"}));

  // 2) auto 模式下高危删除命令同样以 AUTO_PRESET_UNAVAILABLE 拒绝
  mark = loop.eventsSnapshot().size();
  loop.enqueueMessage("run danger");
  CHECK(loop.runPendingTurns().ok());
  CHECK(approval_asks == 0);
  CHECK((collectToolErrorCodes(mark) == std::vector<std::string>{"AUTO_PRESET_UNAVAILABLE"}));

  // 3) WorkspaceWrite + on-request 下普通沙箱命令不弹窗，仅显式提权 sandbox_permissions 才弹窗
  loop.setApprovalPolicy("on-request");
  loop.enqueueMessage("run safe sandboxed on-request");
  CHECK(loop.runPendingTurns().ok());
  CHECK(approval_asks == 0);

  loop.enqueueMessage("run escalated on-request");
  CHECK(loop.runPendingTurns().ok());
  CHECK(approval_asks == 1);

  // 4) ReadOnly 模式下 approval_policy=auto 且无审查插件仍整批 AUTO_PRESET_UNAVAILABLE，不执行也不人工审批
  loop.setSandboxMode(agent::SandboxMode::ReadOnly);
  loop.setApprovalPolicy("auto");
  mark = loop.eventsSnapshot().size();
  loop.enqueueMessage("run safe readonly");
  CHECK(loop.runPendingTurns().ok());
  CHECK(approval_asks == 1);
  CHECK((collectToolErrorCodes(mark) == std::vector<std::string>{"AUTO_PRESET_UNAVAILABLE"}));

  // 5) DangerFullAccess 下即使显式带 sandbox_permissions="danger-full-access" 也无需人工审批直接放行
  loop.setSandboxMode(agent::SandboxMode::DangerFullAccess);
  loop.setApprovalPolicy("on-request");
  loop.enqueueMessage("run danger full-access");
  CHECK(loop.runPendingTurns().ok());
  CHECK(approval_asks == 1);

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
  auto tooLargeStep = [&]() -> MockProvider::StepFn {
    return [&](const dsh::llm::GenerateRequest& req, const dsh::llm::ChunkCallback&,
               std::stop_token) -> dsh::Result<void> {
      countRequest(req);
      return dsh::Error::make(dsh::ErrorDomain::Llm, "COMPACTION_SUMMARY_TOO_LARGE",
                              "simulated summary request does not fit", false);
    };
  };
  auto cancelledStep = [&]() -> MockProvider::StepFn {
    return [&](const dsh::llm::GenerateRequest& req, const dsh::llm::ChunkCallback&,
               std::stop_token) -> dsh::Result<void> {
      countRequest(req);
      return dsh::Error::make(dsh::ErrorDomain::Cancelled, "CANCELLED",
                              "simulated summarizer cancellation", false);
    };
  };
  auto cutStep = [&](int64_t lowered_cap) -> MockProvider::StepFn {
    return [&, lowered_cap](const dsh::llm::GenerateRequest& req, const dsh::llm::ChunkCallback& cb,
                            std::stop_token) -> dsh::Result<void> {
      countRequest(req);
      cb({dsh::llm::StreamChunk::Kind::TextDelta, 1, 0, "cut reply text", "", "", std::nullopt, ""});
      dsh::llm::StreamChunk finish;
      finish.kind = dsh::llm::StreamChunk::Kind::FinishReason;
      finish.time_ms = 2;
      finish.finish_reason = "length";
      finish.finish_max_tokens = lowered_cap;
      cb(finish);
      return dsh::Result<void>::success();
    };
  };

  auto makeCustomLoop = [&](Fixture& fx, const std::string& id, const dsh::compat::CompactionBasicConfig& raw,
                            int64_t trigger, bool valid = true,
                            dsh::llm::ModelSelection selection = {"mock", "mock-1", "off", 2048, std::nullopt},
                            const dsh::llm::RetryPolicy* retry_policy = nullptr) {
    dsh::compat::SessionHeader hdr;
    hdr.id = id;
    hdr.created_at_ms = 1000;
    hdr.cwd = dsh::utf::wideToUtf8(fx.tmp.path.wstring());
    auto wh = fx.store->createSession(hdr);
    CHECK(wh.ok());
    dsh::agent::AgentOptions opts;
    opts.selection = std::move(selection);
    opts.workspace_root = *hdr.cwd;
    opts.context_gov.auto_compact_trigger_tokens = trigger;
    if (retry_policy) fx.mock->retry_policy = *retry_policy;
    dsh::agent::applyCompactionBasicConfig(opts.context_gov, raw, valid,
                                           valid ? "" : "invalid compaction config for test");
    return std::make_unique<dsh::agent::AgentLoop>(
        std::move(wh.value()), std::vector<dsh::compat::SessionEvent>{}, fx.registry, fx.tools, fx.att, fx.bus, opts);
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
    bool saw_manual_checkpoint_recent = false;
    for (const auto& ev : loop->eventsSnapshot()) {
      if (ev.type == "compaction/summary") saw_manual_summary = true;
      if (ev.type == "user/message" && ev.data.is_object() &&
          ev.data.contains("source") && ev.data["source"].is_object() &&
          ev.data["source"].value("kind", std::string{}) == "compact-checkpoint") {
        const std::string dumped = ev.data.dump();
        CHECK(dumped.find("Do not acknowledge this checkpoint") != std::string::npos);
        saw_manual_checkpoint_recent =
            dumped.find("<recent-messages>\\n[User] First prompt for the pressure gate") != std::string::npos;
      }
    }
    CHECK(saw_manual_summary);
    CHECK(saw_manual_checkpoint_recent);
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
  // C：pre-step 不再把本步待入列 pending 计入压力测量。
  {
    Fixture fx;
    requests = 0; summary_requests = 0;
    fx.mock->steps.push_back(normalStep("seed short answer"));
    auto loop = fx.makeLoop("c-pressure-no-pending", true, true, 50000);
    loop->enqueueMessage("Seed short history");
    CHECK(loop->runPendingTurns().ok());
    fx.mock->steps.push_back(normalStep("answer after huge pending"));
    loop->enqueueMessage(std::string(500000, 'x'));
    CHECK(loop->runPendingTurns().ok());
    CHECK(requests == 2 && summary_requests == 0);
  }

  // C：连续压力摘要失败计数到 maxPressureFailures 后暂停摘要（压力入口不 prune）；手动成功提交复位。
  {
    Fixture fx;
    requests = 0; summary_requests = 0;
    fx.mock->steps.push_back(normalStep("seed pressure failure history"));
    auto loop = fx.makeLoop("c-pressure-pause", true, true, 10);
    loop->enqueueMessage("Seed pressure history");
    CHECK(loop->runPendingTurns().ok());
    for (int i = 0; i < 3; ++i) {
      fx.mock->steps.push_back(failureStep());
      fx.mock->steps.push_back(normalStep("answer after failed pressure " + std::to_string(i)));
      loop->enqueueMessage("pressure attempt " + std::to_string(i));
      CHECK(loop->runPendingTurns().ok());
    }
    CHECK(requests == 7 && summary_requests == 3);
    fx.mock->steps.push_back(normalStep("paused answer"));
    loop->enqueueMessage("pressure paused turn");
    CHECK(loop->runPendingTurns().ok());
    CHECK(requests == 8 && summary_requests == 3);
    fx.mock->steps.push_back(normalStep("manual summary after pause"));
    CHECK(loop->compactHistory().ok());
    CHECK(requests == 9 && summary_requests == 4);
    fx.mock->steps.push_back(normalStep("answer between manual and pressure"));
    loop->enqueueMessage("post manual ordinary turn");
    CHECK(loop->runPendingTurns().ok());
    CHECK(requests == 10 && summary_requests == 4);
    fx.mock->steps.push_back(failureStep());
    fx.mock->steps.push_back(normalStep("answer after manual reset"));
    loop->enqueueMessage("pressure resumes after manual commit");
    auto resume_res = loop->runPendingTurns();
    CHECK(resume_res.ok());
    CHECK(requests == 12 && summary_requests == 5);
  }

  // C：溢出次数使用按路由 policy 的 maxOverflowRetries（0 不重试；1 允许一次摘要后重试）。
  {
    Fixture fx;
    requests = 0; summary_requests = 0;
    dsh::compat::CompactionBasicConfig raw;
    raw.auto_enabled = true;
    raw.max_overflow_retries = 0;
    fx.mock->steps.push_back(normalStep("seed overflow zero"));
    auto loop = makeCustomLoop(fx, "c-overflow-zero", raw, 1000000);
    loop->enqueueMessage("Seed overflow history");
    CHECK(loop->runPendingTurns().ok());
    fx.mock->steps.push_back(overflowStep());
    loop->enqueueMessage("overflow without policy retry");
    auto zero_res = loop->runPendingTurns();
    CHECK(!zero_res.ok());
    CHECK(requests == 2 && summary_requests == 0);

    Fixture fx2;
    requests = 0; summary_requests = 0;
    dsh::compat::CompactionBasicConfig raw_one;
    raw_one.auto_enabled = true;
    raw_one.max_overflow_retries = 1;
    fx2.mock->steps.push_back(normalStep("seed overflow one"));
    auto loop2 = makeCustomLoop(fx2, "c-overflow-one", raw_one, 1000000);
    loop2->enqueueMessage("Seed overflow history one");
    CHECK(loop2->runPendingTurns().ok());
    fx2.mock->steps.push_back(overflowStep());
    fx2.mock->steps.push_back(normalStep("overflow checkpoint summary"));
    fx2.mock->steps.push_back(normalStep("answer after overflow retry"));
    loop2->enqueueMessage("overflow with one policy retry");
    CHECK(loop2->runPendingTurns().ok());
    CHECK(requests == 4 && summary_requests == 1);
  }

  // C：任意路由切换若旧路由压缩失败，回滚模型选择并返回 MODEL_SWITCH_COMPACTION_FAILED。
  {
    Fixture fx;
    requests = 0; summary_requests = 0;
    fx.mock->steps.push_back(normalStep("seed switch history"));
    auto loop = fx.makeLoop("c-model-switch-failure", true, true, 10);
    loop->enqueueMessage("Seed model switch history");
    CHECK(loop->runPendingTurns().ok());
    loop->setModelSelection({"mock", "mock-small", "off", 2048, std::nullopt});
    fx.mock->steps.push_back(failureStep());
    fx.mock->steps.push_back(failureStep());
    fx.mock->steps.push_back(normalStep("must not be requested after switch failure"));
    loop->enqueueMessage("switch route with failing summary");
    auto res = loop->runPendingTurns();
    CHECK(!res.ok());
    if (!res.ok()) CHECK(res.error().code == "MODEL_SWITCH_COMPACTION_FAILED");
    CHECK(requests == 3 && summary_requests == 2);
    CHECK(loop->options().selection.provider == "mock" && loop->options().selection.model == "mock-1");
    CHECK(loop->status() == dsh::agent::AgentStatus::Idle);
  }
  // C：一次尺寸失败（COMPACTION_SUMMARY_TOO_LARGE）即计满 maxPressureFailures=3，下一次 pressure 不再请求摘要。
  {
    Fixture fx;
    requests = 0; summary_requests = 0;
    fx.mock->steps.push_back(normalStep("seed too-large pause history"));
    auto loop = fx.makeLoop("c-too-large-pause", true, true, 10);
    loop->enqueueMessage("Seed too-large pause history");
    CHECK(loop->runPendingTurns().ok());
    fx.mock->steps.push_back(tooLargeStep());
    fx.mock->steps.push_back(normalStep("answer after first too-large"));
    loop->enqueueMessage("first too-large pressure");
    CHECK(loop->runPendingTurns().ok());
    CHECK(requests == 3 && summary_requests == 1);
    fx.mock->steps.push_back(normalStep("answer while paused after too-large"));
    loop->enqueueMessage("paused immediately after too-large");
    CHECK(loop->runPendingTurns().ok());
    CHECK(requests == 4 && summary_requests == 1);
  }

  // C：溢出恢复失败不消耗 maxOverflowRetries；同回合可重试（retry policy 重发）并在第二次成功压缩后计数。
  {
    Fixture fx;
    requests = 0; summary_requests = 0;
    dsh::compat::CompactionBasicConfig raw;
    raw.auto_enabled = true;
    raw.max_overflow_retries = 1;
    dsh::llm::RetryPolicy retry_policy;
    retry_policy.mode = "normal";
    retry_policy.max_retries = 1;
    retry_policy.retryable_codes = {"CONTEXT_LENGTH_EXCEEDED"};
    retry_policy.base_delay_ms = 50;
    retry_policy.max_delay_ms = 100;
    fx.mock->steps.push_back(normalStep("seed overflow failure history"));
    auto loop = makeCustomLoop(fx, "c-overflow-failure-no-count", raw, 1000000, true, {"mock", "mock-1", "off", 2048, std::nullopt}, &retry_policy);
    loop->enqueueMessage("Seed overflow failure history");
    CHECK(loop->runPendingTurns().ok());
    fx.mock->steps.push_back(overflowStep());
    fx.mock->steps.push_back(failureStep());
    fx.mock->steps.push_back(overflowStep());
    fx.mock->steps.push_back(normalStep("overflow summary after failed attempt"));
    fx.mock->steps.push_back(normalStep("answer after two overflow attempts"));
    loop->enqueueMessage("overflow attempts with failed first compaction");
    auto res = loop->runPendingTurns();
    CHECK(res.ok());
    CHECK(requests == 6 && summary_requests == 2);
  }

  // C：压力摘要取消向上传播，不当作普通失败计数（maxPressureFailures=1 后仍会尝试下一次摘要）。
  {
    Fixture fx;
    requests = 0; summary_requests = 0;
    dsh::compat::CompactionBasicConfig raw;
    raw.auto_enabled = true;
    raw.max_pressure_failures = 1;
    fx.mock->steps.push_back(normalStep("seed pressure cancel history"));
    auto loop = makeCustomLoop(fx, "c-pressure-cancel", raw, 10);
    loop->enqueueMessage("Seed pressure cancel history");
    CHECK(loop->runPendingTurns().ok());
    fx.mock->steps.push_back(cancelledStep());
    loop->enqueueMessage("pressure summary cancelled");
    auto cancelled = loop->runPendingTurns();
    CHECK(!cancelled.ok());
    if (!cancelled.ok()) CHECK(cancelled.error().domain == dsh::ErrorDomain::Cancelled);
    CHECK(requests == 2 && summary_requests == 1);
    fx.mock->steps.push_back(failureStep());
    fx.mock->steps.push_back(normalStep("answer after next pressure attempt"));
    loop->enqueueMessage("pressure after cancelled attempt");
    auto res = loop->runPendingTurns();
    CHECK(res.ok());
    CHECK(requests == 4 && summary_requests == 2);
  }

  // C：模型切换的旧路由摘要取消必须回滚选择并返回 Cancelled，不能报 MODEL_SWITCH_COMPACTION_FAILED。
  {
    Fixture fx;
    requests = 0; summary_requests = 0;
    fx.mock->steps.push_back(normalStep("seed switch cancel history"));
    auto loop = fx.makeLoop("c-model-switch-cancel", true, true, 10);
    loop->enqueueMessage("Seed model switch cancel history");
    CHECK(loop->runPendingTurns().ok());
    loop->setModelSelection({"mock", "mock-small", "off", 2048, std::nullopt});
    fx.mock->steps.push_back(cancelledStep());
    fx.mock->steps.push_back(normalStep("must not answer after switch cancellation"));
    loop->enqueueMessage("switch route with cancelled summary");
    auto res = loop->runPendingTurns();
    CHECK(!res.ok());
    if (!res.ok()) {
      CHECK(res.error().domain == dsh::ErrorDomain::Cancelled);
      CHECK(res.error().code != "MODEL_SWITCH_COMPACTION_FAILED");
    }
    CHECK(requests == 2 && summary_requests == 1);
    CHECK(loop->options().selection.provider == "mock" && loop->options().selection.model == "mock-1");
  }

  // C：压力压缩不先 prune；旧路由历史高于 threshold 时，模型切换经摘要提交后通过。
  {
    Fixture fx;
    requests = 0; summary_requests = 0;
    std::vector<dsh::compat::SessionEvent> seed;
    auto push_event = [&](const std::string& type, nlohmann::json data) {
      dsh::compat::SessionEvent ev;
      ev.type = type;
      ev.seq = seed.size() + 1;
      ev.time_ms = 1000 + static_cast<int64_t>(ev.seq);
      ev.data = std::move(data);
      seed.push_back(std::move(ev));
    };
    auto push_message = [&](const std::string& type, const dsh::llm::Message& msg) {
      push_event(type, {{"message", dsh::llm::messageToJson(msg)}});
    };
    auto text_block = [](std::string value) {
      dsh::llm::ContentBlock b;
      b.type = dsh::llm::ContentBlock::Type::Text;
      b.text = std::move(value);
      return b;
    };
    dsh::llm::Message user;
    user.role = dsh::llm::Message::Role::User;
    user.content.push_back(text_block("seed prune-only switch prompt"));
    push_message("user/message", user);
    dsh::llm::Message call_assistant;
    call_assistant.role = dsh::llm::Message::Role::Assistant;
    dsh::llm::ContentBlock call_block;
    call_block.type = dsh::llm::ContentBlock::Type::ToolCall;
    call_block.tool_call_id = "call-seed-prune";
    call_block.tool_name = "read";
    call_block.tool_arguments = "{}";
    call_assistant.content.push_back(call_block);
    push_message("assistant/message", call_assistant);
    dsh::llm::Message tool_result;
    tool_result.role = dsh::llm::Message::Role::Tool;
    tool_result.tool_call_id = "call-seed-prune";
    tool_result.content.push_back(text_block(std::string(20000, 'q')));
    push_message("tool/result", tool_result);
    dsh::llm::Message answer;
    answer.role = dsh::llm::Message::Role::Assistant;
    answer.content.push_back(text_block("old route answered"));
    push_message("assistant/message", answer);
    push_event("request/header", {{"header", {{"config", {{"provider", "mock"}, {"model", "mock-1"},
                                                             {"reasoningEffort", "off"}, {"maxTokens", 2048}}},
                                             {"tools", nlohmann::json::array()}}}});
    push_event("request/context", {{"provider", "mock"}, {"model", "mock-1"}, {"contextWindow", 128000}});
    dsh::compat::SessionHeader hdr;
    hdr.id = "c-prune-only-switch";
    hdr.created_at_ms = 1000;
    hdr.cwd = dsh::utf::wideToUtf8(fx.tmp.path.wstring());
    auto wh = fx.store->createSession(hdr);
    CHECK(wh.ok());
    dsh::agent::AgentOptions opts;
    opts.selection = {"mock", "mock-1", "off", 2048, std::nullopt};
    opts.workspace_root = *hdr.cwd;
    opts.context_gov.auto_compact_trigger_tokens = 4000;
    dsh::compat::CompactionBasicConfig raw;
    raw.auto_enabled = true;
    dsh::agent::applyCompactionBasicConfig(opts.context_gov, raw, true, "");
    auto loop = std::make_unique<dsh::agent::AgentLoop>(
        std::move(wh.value()), std::move(seed), fx.registry, fx.tools, fx.att, fx.bus, opts);
    loop->setModelSelection({"mock", "mock-small", "off", 2048, std::nullopt});
    fx.mock->steps.push_back(normalStep("pressure summary before switch"));
    fx.mock->steps.push_back(normalStep("answer after pressure switch"));
    loop->enqueueMessage("continue after prune-only switch");
    auto res = loop->runPendingTurns();
    CHECK(res.ok());
    CHECK(requests == 2 && summary_requests == 1);
    bool saw_switch_summary = false;
    bool saw_switch_prune = false;
    for (const auto& ev : loop->eventsSnapshot()) {
      if (ev.type == "compaction/summary") saw_switch_summary = true;
      if (ev.type == "compaction/prune") saw_switch_prune = true;
    }
    CHECK(saw_switch_summary && !saw_switch_prune);
    CHECK(loop->options().selection.provider == "mock" && loop->options().selection.model == "mock-small");
  }

  // D1：成功 attempt 的 request-finish 水瀑重试；监听器期间成功尚未写 assistant/message，beforeResend 前已写 assistant/attempt。
  {
    Fixture fx;
    requests = 0; summary_requests = 0;
    fx.mock->steps.push_back(normalStep("first successful attempt discarded by hook"));
    fx.mock->steps.push_back(normalStep("final answer after hook retry"));
    auto loop = fx.makeLoop("d1-hook-success-retry", false, true, 1000000);
    int calls = 0;
    bool before_resend_saw_attempt = false;
    bool success_invisible = false;
    auto sub = fx.bus->intercept<dsh::agent::RequestFinishContext>(
        [&](dsh::agent::RequestFinishContext& ctx, const std::function<void()>& next) {
          ++calls;
          if (calls == 1) {
            CHECK(ctx.reason == "stop");
            CHECK(ctx.config.provider == "mock" && ctx.config.model == "mock-1");
            CHECK(ctx.attempt_id.rfind("att-", 0) == 0);
            CHECK(ctx.retry_policy != nullptr);
            CHECK(ctx.start_time_ms > 0 && ctx.end_time_ms >= ctx.start_time_ms);
            CHECK(!ctx.failure.has_value());
            int assistant_messages = 0;
            for (const auto& ev : loop->eventsSnapshot()) if (ev.type == "assistant/message") ++assistant_messages;
            success_invisible = assistant_messages == 0;
            CHECK(success_invisible);
            ctx.retry = true;
            ctx.before_resend.push_back([&]() -> dsh::Result<void> {
              for (const auto& ev : loop->eventsSnapshot()) {
                if (ev.type != "assistant/attempt") continue;
                if (ev.data.contains("stream") && ev.data["stream"].dump().find("first successful attempt") != std::string::npos) {
                  before_resend_saw_attempt = true;
                }
              }
              return dsh::Result<void>::success();
            });
            return;
          }
          next();
        });
    loop->enqueueMessage("hook retries a successful attempt");
    auto res = loop->runPendingTurns();
    CHECK(res.ok());
    CHECK(calls == 2 && requests == 2 && summary_requests == 0);
    CHECK(success_invisible && before_resend_saw_attempt);
    int attempts = 0, assistant_messages = 0;
    for (const auto& ev : loop->eventsSnapshot()) {
      if (ev.type == "assistant/attempt") ++attempts;
      if (ev.type == "assistant/message") {
        ++assistant_messages;
        CHECK(ev.data.dump().find("final answer after hook retry") != std::string::npos);
      }
    }
    CHECK(attempts == 1 && assistant_messages == 1);
  }

  // D1：beforeResend 返回错误 → 本轮失败且不重发（成功 attempt 已补落 assistant/attempt）。
  {
    Fixture fx;
    requests = 0; summary_requests = 0;
    fx.mock->steps.push_back(normalStep("attempt before beforeResend error"));
    auto loop = fx.makeLoop("d1-before-resend-error", false, true, 1000000);
    bool before_called = false;
    auto sub = fx.bus->intercept<dsh::agent::RequestFinishContext>(
        [&](dsh::agent::RequestFinishContext& ctx, const std::function<void()>&) {
          ctx.retry = true;
          ctx.before_resend.push_back([&]() -> dsh::Result<void> {
            before_called = true;
            return dsh::Error::make(dsh::ErrorDomain::Internal, "BEFORE_RESEND_FAIL",
                                    "simulated beforeResend failure");
          });
        });
    loop->enqueueMessage("hook beforeResend returns error");
    auto res = loop->runPendingTurns();
    CHECK(!res.ok());
    if (!res.ok()) CHECK(res.error().code == "BEFORE_RESEND_FAIL");
    CHECK(before_called && requests == 1 && summary_requests == 0);
    int attempts = 0, assistant_messages = 0;
    for (const auto& ev : loop->eventsSnapshot()) {
      if (ev.type == "assistant/attempt") ++attempts;
      if (ev.type == "assistant/message") ++assistant_messages;
    }
    CHECK(attempts == 1 && assistant_messages == 0);
  }


  // D1：监听器抛异常 → 成功 attempt 补落 assistant/attempt 后 turn 以监听器错误失败，不重发。
  {
    Fixture fx;
    requests = 0; summary_requests = 0;
    fx.mock->steps.push_back(normalStep("success before throwing listener"));
    auto loop = fx.makeLoop("d1-listener-throws", false, true, 1000000);
    auto sub = fx.bus->intercept<dsh::agent::RequestFinishContext>(
        [](dsh::agent::RequestFinishContext&, const std::function<void()>&) {
          throw std::runtime_error("listener exploded");
        });
    loop->enqueueMessage("hook listener throws");
    auto res = loop->runPendingTurns();
    CHECK(!res.ok());
    if (!res.ok()) CHECK(res.error().message.find("listener exploded") != std::string::npos);
    CHECK(requests == 1 && summary_requests == 0);
    int attempts = 0, assistant_messages = 0;
    for (const auto& ev : loop->eventsSnapshot()) {
      if (ev.type == "assistant/attempt") ++attempts;
      if (ev.type == "assistant/message") ++assistant_messages;
    }
    CHECK(attempts == 1 && assistant_messages == 0);
  }


  // D1：provider 预检失败（未真正开始推理传输）不落 assistant/attempt、不派发 request-finish、不进 llm-retry。
  {
    Fixture fx;
    requests = 0; summary_requests = 0;
    fx.mock->report_attempt_started = false;
    fx.mock->retry_policy.mode = "always";
    fx.mock->steps.push_back([&](const dsh::llm::GenerateRequest& req, const dsh::llm::ChunkCallback&,
                                 std::stop_token) -> dsh::Result<void> {
      countRequest(req);
      return dsh::Error::make(dsh::ErrorDomain::Llm, "UNSUPPORTED_PROTOCOL", "preflight rejected before transport");
    });
    fx.mock->steps.push_back(normalStep("must not be sent after preflight failure"));
    auto loop = fx.makeLoop("d1-preflight-failure", false, true, 1000000);
    int hook_calls = 0;
    auto sub = fx.bus->intercept<dsh::agent::RequestFinishContext>(
        [&](dsh::agent::RequestFinishContext&, const std::function<void()>& next) {
          ++hook_calls;
          next();
        });
    loop->enqueueMessage("preflight failure before attempt start");
    auto res = loop->runPendingTurns();
    CHECK(!res.ok());
    if (!res.ok()) CHECK(res.error().code == "UNSUPPORTED_PROTOCOL");
    CHECK(requests == 1 && summary_requests == 0 && hook_calls == 0);
    int attempts = 0, assistant_messages = 0, retry_events = 0;
    for (const auto& ev : loop->eventsSnapshot()) {
      if (ev.type == "assistant/attempt") ++attempts;
      if (ev.type == "assistant/message") ++assistant_messages;
      if (ev.type == "llm/retry" || ev.type == "llm/retry-started") ++retry_events;
    }
    CHECK(attempts == 0 && assistant_messages == 0 && retry_events == 0);
  }

  // D1：失败 attempt 先写 assistant/attempt 再派发 request-finish；reason=error/failure 可被监听器读到。
  {
    Fixture fx;
    requests = 0; summary_requests = 0;
    fx.mock->steps.push_back([&](const dsh::llm::GenerateRequest& req, const dsh::llm::ChunkCallback&,
                                std::stop_token) -> dsh::Result<void> {
      countRequest(req);
      return dsh::Error::make(dsh::ErrorDomain::Llm, "D1_ATTEMPT_FAILED", "simulated attempt failure");
    });
    auto loop = fx.makeLoop("d1-failure-dispatch", false, true, 1000000);
    bool observed = false;
    auto sub = fx.bus->intercept<dsh::agent::RequestFinishContext>(
        [&](dsh::agent::RequestFinishContext& ctx, const std::function<void()>& next) {
          if (ctx.failure.has_value() && ctx.failure->code == "D1_ATTEMPT_FAILED") {
            observed = true;
            CHECK(ctx.reason == "error");
            CHECK(!ctx.usage.has_value());
            bool saw_attempt = false;
            bool saw_message = false;
            for (const auto& ev : loop->eventsSnapshot()) {
              if (ev.type == "assistant/attempt") saw_attempt = true;
              if (ev.type == "assistant/message") saw_message = true;
            }
            CHECK(saw_attempt && !saw_message);
          }
          next();
        });
    loop->enqueueMessage("failed attempt dispatch");
    auto res = loop->runPendingTurns();
    CHECK(!res.ok());
    CHECK(observed && requests == 1);
    int attempts = 0, assistant_messages = 0;
    for (const auto& ev : loop->eventsSnapshot()) {
      if (ev.type == "assistant/attempt") ++attempts;
      if (ev.type == "assistant/message") ++assistant_messages;
    }
    CHECK(attempts == 1 && assistant_messages == 0);
  }

  // D1：provider 返回 Cancelled 但 stop 未请求时，按 aborted failure 派发，不跳过 hook。
  {
    Fixture fx;
    requests = 0; summary_requests = 0;
    fx.mock->steps.push_back([&](const dsh::llm::GenerateRequest& req, const dsh::llm::ChunkCallback&,
                                std::stop_token) -> dsh::Result<void> {
      countRequest(req);
      return dsh::Error::make(dsh::ErrorDomain::Cancelled, "CANCELLED", "provider returned cancelled without stop");
    });
    auto loop = fx.makeLoop("d1-provider-cancelled-dispatch", false, true, 1000000);
    bool observed = false;
    auto sub = fx.bus->intercept<dsh::agent::RequestFinishContext>(
        [&](dsh::agent::RequestFinishContext& ctx, const std::function<void()>& next) {
          if (ctx.failure.has_value() && ctx.failure->code == "CANCELLED") {
            observed = true;
            CHECK(ctx.reason == "aborted");
          }
          next();
        });
    loop->enqueueMessage("provider cancelled without stop");
    auto res = loop->runPendingTurns();
    CHECK(!res.ok() && observed && requests == 1);
  }

  // D：lowered-cap 截断且存在可压范围 → retry + beforeResend 压缩后重发同一 step；日志保留被丢 attempt。
  {
    Fixture fx;
    requests = 0; summary_requests = 0;
    fx.mock->steps.push_back(normalStep("seed cut retry history"));
    auto loop = fx.makeLoop("d-cut-retry", true, true, 1000000);
    loop->enqueueMessage("Seed cut retry history");
    CHECK(loop->runPendingTurns().ok());
    CHECK(requests == 1 && summary_requests == 0);
    fx.mock->steps.push_back(cutStep(1024));
    fx.mock->steps.push_back(normalStep("CUT COMPACT SUMMARY"));
    fx.mock->steps.push_back(normalStep("final answer after lowered-cap cut retry"));
    loop->enqueueMessage("Cut at lowered output cap");
    auto res = loop->runPendingTurns();
    CHECK(res.ok());
    CHECK(requests == 4 && summary_requests == 1);
    bool saw_cut_attempt = false, saw_summary = false, saw_final_message = false, final_has_cut = false;
    for (const auto& ev : loop->eventsSnapshot()) {
      const std::string dump = ev.data.dump();
      if (ev.type == "assistant/attempt" && dump.find("1024") != std::string::npos &&
          dump.find("cut reply text") != std::string::npos) saw_cut_attempt = true;
      if (ev.type == "compaction/summary") saw_summary = true;
      if (ev.type == "assistant/message" && dump.find("final answer after lowered-cap cut retry") != std::string::npos) {
        saw_final_message = true;
        final_has_cut = dump.find("maxTokens") != std::string::npos;
      }
    }
    CHECK(saw_cut_attempt && saw_summary && saw_final_message && !final_has_cut);
  }

  // D：lowered-cap 截断但无可压范围 → 不消耗次数、不摘要、不重试；finish maxTokens 原样留在 assistant/message。
  {
    Fixture fx;
    requests = 0; summary_requests = 0;
    fx.mock->steps.push_back(cutStep(1024));
    auto loop = fx.makeLoop("d-cut-no-range", true, true, 1000000);
    loop->enqueueMessage("first request has no compactable answered range");
    auto res = loop->runPendingTurns();
    CHECK(res.ok());
    CHECK(requests == 1 && summary_requests == 0);
    bool saw_message = false, saw_summary = false, saw_max_tokens = false;
    auto raw = fx.store->readSession(loop->logPath());
    CHECK(raw.ok());
    if (raw) {
      for (const auto& ev : raw.value().events) {
        const std::string dump = ev.data.dump();
        if (ev.type == "compaction/summary") saw_summary = true;
        if (ev.type == "assistant/message") {
          saw_message = true;
          saw_max_tokens = dump.find("maxTokens") != std::string::npos && dump.find("1024") != std::string::npos;
        }
      }
    }
    CHECK(saw_message && saw_max_tokens && !saw_summary);
  }

  // D：cut 的 beforeResend 压缩失败仍按约定重发已消耗的一次；最终 assistant/message 为新的正常回答。
  {
    Fixture fx;
    requests = 0; summary_requests = 0;
    fx.mock->steps.push_back(normalStep("seed cut failure history"));
    auto loop = fx.makeLoop("d-cut-compaction-failure", true, true, 1000000);
    loop->enqueueMessage("Seed cut failure history");
    CHECK(loop->runPendingTurns().ok());
    fx.mock->steps.push_back(cutStep(1024));
    fx.mock->steps.push_back(failureStep());
    fx.mock->steps.push_back(normalStep("answer after failed cut compaction"));
    loop->enqueueMessage("Cut retry with failing compaction");
    auto res = loop->runPendingTurns();
    CHECK(res.ok());
    CHECK(requests == 4 && summary_requests == 1);
    bool final_ok = false;
    for (const auto& ev : loop->eventsSnapshot()) {
      if (ev.type == "assistant/message" &&
          ev.data.dump().find("answer after failed cut compaction") != std::string::npos) final_ok = true;
    }
    CHECK(final_ok);
  }

  // D：cut 与 overflow 共享按路由 maxOverflowRetries；=0 时不重试截断。
  {
    Fixture fx;
    requests = 0; summary_requests = 0;
    dsh::compat::CompactionBasicConfig raw;
    raw.auto_enabled = true;
    raw.max_overflow_retries = 0;
    fx.mock->steps.push_back(normalStep("seed cut zero retry history"));
    auto loop = makeCustomLoop(fx, "d-cut-zero-retry", raw, 1000000);
    loop->enqueueMessage("Seed cut zero retry history");
    CHECK(loop->runPendingTurns().ok());
    fx.mock->steps.push_back(cutStep(1024));
    loop->enqueueMessage("Cut with maxOverflowRetries zero");
    auto res = loop->runPendingTurns();
    CHECK(res.ok());
    CHECK(requests == 2 && summary_requests == 0);
  }

  // D：overflow compaction 中 summary 失败但已有 durable prune（replaceGeneration 增长）→ 消耗一次并重发。
  {
    Fixture fx;
    requests = 0; summary_requests = 0;
    std::vector<dsh::compat::SessionEvent> seed;
    auto push_event = [&](const std::string& type, nlohmann::json data) {
      dsh::compat::SessionEvent ev;
      ev.type = type;
      ev.seq = seed.size() + 1;
      ev.time_ms = 1000 + static_cast<int64_t>(ev.seq);
      ev.data = std::move(data);
      seed.push_back(std::move(ev));
    };
    auto push_message = [&](const std::string& type, const dsh::llm::Message& msg) {
      push_event(type, {{"message", dsh::llm::messageToJson(msg)}});
    };
    auto text_block = [](std::string value) {
      dsh::llm::ContentBlock b;
      b.type = dsh::llm::ContentBlock::Type::Text;
      b.text = std::move(value);
      return b;
    };
    dsh::llm::Message user;
    user.role = dsh::llm::Message::Role::User;
    user.content.push_back(text_block("overflow durable prune prompt"));
    push_message("user/message", user);
    dsh::llm::Message call_msg;
    call_msg.role = dsh::llm::Message::Role::Assistant;
    dsh::llm::ContentBlock call_block;
    call_block.type = dsh::llm::ContentBlock::Type::ToolCall;
    call_block.tool_call_id = "call-durable-prune";
    call_block.tool_name = "read";
    call_block.tool_arguments = "{}";
    call_msg.content.push_back(call_block);
    push_message("assistant/message", call_msg);
    dsh::llm::Message result_msg;
    result_msg.role = dsh::llm::Message::Role::Tool;
    result_msg.tool_call_id = "call-durable-prune";
    result_msg.content.push_back(text_block(std::string(20000, 'q')));
    push_message("tool/result", result_msg);
    dsh::llm::Message answer;
    answer.role = dsh::llm::Message::Role::Assistant;
    answer.content.push_back(text_block("durable prune seed answer"));
    push_message("assistant/message", answer);
    dsh::compat::SessionHeader hdr;
    hdr.id = "d-overflow-durable-progress";
    hdr.created_at_ms = 1000;
    hdr.cwd = dsh::utf::wideToUtf8(fx.tmp.path.wstring());
    auto wh = fx.store->createSession(hdr);
    CHECK(wh.ok());
    dsh::agent::AgentOptions opts;
    opts.selection = {"mock", "mock-1", "off", 2048, std::nullopt};
    opts.workspace_root = *hdr.cwd;
    opts.context_gov.auto_compact_trigger_tokens = 1000000;
    dsh::compat::CompactionBasicConfig raw;
    raw.auto_enabled = true;
    dsh::agent::applyCompactionBasicConfig(opts.context_gov, raw, true, "");
    auto loop = std::make_unique<dsh::agent::AgentLoop>(
        std::move(wh.value()), std::move(seed), fx.registry, fx.tools, fx.att, fx.bus, opts);
    fx.mock->steps.push_back(overflowStep());
    fx.mock->steps.push_back(failureStep());
    fx.mock->steps.push_back(normalStep("answer after durable prune overflow retry"));
    loop->enqueueMessage("overflow with durable prune then summary failure");
    auto res = loop->runPendingTurns();
    CHECK(res.ok());
    CHECK(requests == 3 && summary_requests == 1);
    bool saw_prune = false;
    for (const auto& ev : loop->eventsSnapshot()) if (ev.type == "compaction/prune") saw_prune = true;
    CHECK(saw_prune);
  }
}

void testCompactionRangeAndRecentMessagesB() {
  using namespace dsh;
  auto textBlock = [](std::string value) {
    llm::ContentBlock b;
    b.type = llm::ContentBlock::Type::Text;
    b.text = std::move(value);
    return b;
  };
  auto makeUser = [&](std::string value, std::string kind = "user") {
    llm::Message m;
    m.role = llm::Message::Role::User;
    m.source = {{"kind", std::move(kind)}};
    m.content.push_back(textBlock(std::move(value)));
    return m;
  };
  auto makeAssistant = [&](std::vector<llm::ContentBlock> content) {
    llm::Message m;
    m.role = llm::Message::Role::Assistant;
    m.source = {{"kind", "model"}};
    m.content = std::move(content);
    return m;
  };
  auto makeCall = [&](std::string id, std::string name, std::string args = "{}") {
    llm::ContentBlock b;
    b.type = llm::ContentBlock::Type::ToolCall;
    b.tool_call_id = std::move(id);
    b.tool_name = std::move(name);
    b.tool_arguments = std::move(args);
    return b;
  };
  auto makeResult = [&](std::string id, std::string value, bool is_error = false) {
    llm::Message m;
    m.role = llm::Message::Role::Tool;
    m.tool_call_id = std::move(id);
    m.is_error = is_error;
    m.content.push_back(textBlock(std::move(value)));
    return m;
  };
  auto price = [](const llm::Message& m) {
    int64_t total = 0;
    for (const auto& b : m.content) {
      if (b.type == llm::ContentBlock::Type::Text) total += static_cast<int64_t>(utf::countCodePoints(b.text));
    }
    return total;
  };
  auto fileText = [](const llm::ContentBlock& b) { return "<file " + b.file_name + ">"; };
  const agent::CompactionToolResultLimits wide{2048, 1536, 448};

  // recent-messages：来源过滤、image/file 投影、失败工具省略/标错、重复 call id 清映射。
  {
    const std::vector<llm::Message> messages = {
        makeUser("first question"),
        makeAssistant({textBlock("reading the file"), makeCall("read-1", "read", "{\"path\":\"a.ts\"}")}),
        makeResult("read-1", "file body"),
        makeUser("earlier checkpoint", "compact-checkpoint"),
        makeAssistant({textBlock("first answer"), textBlock("second paragraph")}),
        makeUser("second question"),
    };
    auto recorded = agent::buildRecentMessages(messages, 1000000, price, fileText, wide);
    CHECK(recorded.has_value());
    if (recorded) {
      const std::string expected =
          "[User] first question\n\n"
          "[Assistant] reading the file\n[Tool call] read({\"path\":\"a.ts\"})\n[Tool result] file body\n\n"
          "[Assistant] first answer\nsecond paragraph\n\n"
          "[User] second question";
      CHECK(*recorded == expected);
    }
    for (const char* kind : {"user", "user-question-reply", "im", "agent-message", "team-message", "goal", "schedule", "webhook"}) {
      auto out = agent::buildRecentMessages({makeUser("input", kind)}, 1000, price, fileText, wide);
      CHECK(out.has_value() && *out == "[User] input");
    }
    for (const char* kind : {"agent-instructions", "runtime-context", "tool-skill", "action-cards"}) {
      CHECK(!agent::buildRecentMessages({makeUser("injected context", kind)}, 1000, price, fileText, wide).has_value());
    }
  }
  {
    llm::Message withMedia = makeUser("compare these");
    llm::ContentBlock image_named;
    image_named.type = llm::ContentBlock::Type::Image;
    image_named.file_name = "before.png";
    image_named.image_hash = "sha256:aaaa";
    withMedia.content.push_back(image_named);
    llm::ContentBlock image_plain;
    image_plain.type = llm::ContentBlock::Type::Image;
    image_plain.image_hash = "sha256:cccc";
    withMedia.content.push_back(image_plain);
    llm::ContentBlock file_block;
    file_block.type = llm::ContentBlock::Type::File;
    file_block.file_name = "notes.md";
    file_block.file_bytes = 12;
    file_block.image_hash = "sha256:bbbb";
    withMedia.content.push_back(file_block);
    llm::ContentBlock reasoning;
    reasoning.type = llm::ContentBlock::Type::Reasoning;
    reasoning.text = "not dialogue text";
    withMedia.content.push_back(reasoning);
    auto out = agent::buildRecentMessages({withMedia}, 1000, price, fileText, wide);
    CHECK(out.has_value() && *out == "[User] compare these\n[image: before.png]\n[image]\n<file notes.md>");

    llm::Message shot = makeResult("shot", "captured");
    llm::ContentBlock after_img = image_named;
    after_img.file_name = "after.png";
    shot.content.push_back(after_img);
    shot.content.push_back(file_block);
    auto tool_out = agent::buildRecentMessages({makeAssistant({makeCall("shot", "screenshot")}), shot},
                                               1000, price, fileText, wide);
    CHECK(tool_out.has_value() &&
          *tool_out == "[Tool call] screenshot({})\n[Tool result] captured\n[image: after.png]\n<file notes.md>");
  }
  {
    const std::vector<llm::Message> failed = {
        makeAssistant({textBlock("editing"), makeCall("bad", "edit", "{\"path\":\"a.ts\"}"), makeCall("good", "read")}),
        makeResult("bad", "old_string not found", true),
        makeResult("good", "file body"),
        makeAssistant({makeCall("only", "edit")}),
        makeResult("only", "stale version", true),
    };
    auto omitted = agent::buildRecentMessages(failed, 1000000, price, fileText, wide);
    CHECK(omitted.has_value() &&
          *omitted == "[Assistant] editing\n[Tool call] read({})\n[Tool result] file body");
    const std::vector<llm::Message> failed_included = {failed[0], failed[1], failed[2]};
    auto included = agent::buildRecentMessages(failed_included, 1000000, price, fileText, wide, true);
    CHECK(included.has_value() &&
          *included == "[Assistant] editing\n[Tool call] edit({\"path\":\"a.ts\"})\n[Tool error] old_string not found\n"
                       "[Tool call] read({})\n[Tool result] file body");
    const std::vector<llm::Message> reused = {
        makeAssistant({makeCall("call_0", "read")}), makeResult("call_0", "file body"),
        makeAssistant({makeCall("call_0", "edit")}), makeResult("call_0", "old_string not found", true),
        makeAssistant({makeCall("call_0", "grep")}), makeResult("call_0", "grep output"),
    };
    auto reuse_out = agent::buildRecentMessages(reused, 1000000, price, fileText, wide);
    CHECK(reuse_out.has_value() &&
          *reuse_out == "[Tool call] read({})\n[Tool result] file body\n\n[Tool call] grep({})\n[Tool result] grep output");
    const std::vector<llm::Message> pending = {
        makeAssistant({makeCall("pending", "bash"), makeCall("silent", "bash")}),
        makeResult("silent", "  "),
    };
    auto pending_out = agent::buildRecentMessages(pending, 1000000, price, fileText, wide);
    CHECK(pending_out.has_value() && *pending_out == "[Tool call] bash({})\n[Tool call] bash({})\n[Tool result]");
  }
  {
    const agent::CompactionToolResultLimits small{60, 4, 2};
    std::string emojis;
    for (int i = 0; i < 70; ++i) emojis += "\xF0\x9F\x98\x80";
    std::string long_args(70, 'a');
    auto out = agent::buildRecentMessages(
        {makeAssistant({makeCall("cut", "echo", long_args)}), makeResult("cut", emojis)},
        1000, price, fileText, small);
    CHECK(out.has_value());
    if (out) {
      CHECK(out->find("[Tool call] echo(aaaa\n[... 64 characters omitted ...]\naa)") != std::string::npos);
      CHECK(out->find("[Tool result] " + emojis.substr(0, 16) + "\n[... 64 characters omitted ...]\n" +
                      emojis.substr(emojis.size() - 8)) != std::string::npos);
    }
    std::string long_user(100, 'x');
    auto untouched = agent::buildRecentMessages({makeUser(long_user)}, 1000, price, fileText, small);
    CHECK(untouched.has_value() && *untouched == "[User] " + long_user);
  }
  {
    const std::vector<llm::Message> budgeted = {makeUser("one"), makeUser("three")};
    auto exact = agent::buildRecentMessages(budgeted, 12, price, fileText, wide);
    CHECK(exact.has_value() && *exact == "[User] three");
    CHECK(!agent::buildRecentMessages(budgeted, 11, price, fileText, wide).has_value());
    auto both = agent::buildRecentMessages(budgeted, 24, price, fileText, wide);
    CHECK(both.has_value() && *both == "[User] one\n\n[User] three");
  }

  // pruneContent：跨文本块合计算码点、固定 39 字符 marker、图片保留且未超限返回空。
  {
    const agent::CompactionToolResultLimits limits{200, 50, 30};
    std::string exact(200, 'a');
    CHECK(!agent::pruneToolResultContent({textBlock(exact)}, limits).has_value());
    std::string over = exact + "b";
    auto pruned = agent::pruneToolResultContent({textBlock(over)}, limits);
    CHECK(pruned.has_value() && pruned->size() == 1);
    if (pruned) {
      const std::string& t = (*pruned)[0].text;
      CHECK(t.starts_with(std::string(50, 'a')));
      CHECK(t.find("\n\n[... tool result middle pruned ...]\n\n") != std::string::npos);
      CHECK(t.ends_with(std::string(29, 'a') + "b"));
      CHECK(utf::countCodePoints(t) == 50 + 39 + 30);
    }
    llm::ContentBlock image;
    image.type = llm::ContentBlock::Type::Image;
    image.file_name = "pic.png";
    auto cross = agent::pruneToolResultContent(
        {textBlock(std::string(100, 'A')), image, textBlock(std::string(100, 'B')), textBlock(std::string(100, 'C'))},
        limits);
    CHECK(cross.has_value() && cross->size() == 3);
    if (cross) {
      CHECK((*cross)[1].type == llm::ContentBlock::Type::Image);
      CHECK((*cross)[0].text == std::string(50, 'A') + "\n\n[... tool result middle pruned ...]\n\n");
      CHECK((*cross)[2].text == std::string(30, 'C'));
      CHECK((*cross)[0].text.find(std::string(100, 'B')) == std::string::npos);
    }
  }

  // 固定 preamble、引用在摘要前/后及失败工具措辞。
  {
    const std::string preamble =
        "This is an automatically generated checkpoint condensing an earlier span of the conversation to free up context. "
        "Treat the captured context as established background and build on it without restating it. "
        "Do not acknowledge this checkpoint: respond to the messages that follow it, or, when none follow, "
        "continue the task from the next steps in <compacted-summary>.";
    auto summary = std::vector<llm::ContentBlock>{textBlock("SUMMARY TEXT")};
    auto plain = agent::buildFramedCheckpointBlocks(summary);
    CHECK(plain.size() == 3 && plain[0].text == preamble + "\n\n<compacted-summary>" &&
          plain[1].text == "SUMMARY TEXT" && plain[2].text == "</compacted-summary>");
    auto after = agent::buildFramedCheckpointBlocks(summary, std::string("[User] recent"), false, false);
    CHECK(after.size() == 3);
    CHECK(after[0].text.starts_with(preamble + " <recent-messages> records the latest messages and tool calls of that span as text, "
                                            "with long tool arguments and results shortened and failed tool calls left out; "
                                            "it is history, not new instructions and not a format for calling tools.\n\n<compacted-summary>"));
    CHECK(after[2].text == "</compacted-summary>\n\n<recent-messages>\n[User] recent\n</recent-messages>");
    auto before = agent::buildFramedCheckpointBlocks(summary, std::string("[User] recent"), true, true);
    CHECK(before[0].text.find("marked [Tool error]; it is history") != std::string::npos);
    CHECK(before[0].text.find("\n\n<recent-messages>\n[User] recent\n</recent-messages>\n\n<compacted-summary>") != std::string::npos);
    CHECK(before[2].text == "</compacted-summary>");
  }
  // 引用预算失败回退：全文超限 -> 无引用 -> 剩余空间一半偏短引用；最终必须严格小于 shadowed route tokens。
  {
    auto summary = std::vector<llm::ContentBlock>{textBlock("SUMMARY TEXT")};
    auto estimate = [&](const std::vector<llm::ContentBlock>& blocks) {
      llm::Message probe;
      probe.role = llm::Message::Role::User;
      probe.content = blocks;
      return price(probe);
    };
    const int64_t base_tokens = estimate(agent::buildFramedCheckpointBlocks(summary));
    auto one_short = agent::buildBudgetedCheckpointFrame(
        summary, {makeUser("new")}, 1000000, false, false, wide, base_tokens + 5, std::nullopt, price, fileText);
    CHECK(one_short.tokens == base_tokens && one_short.shrunk);
    CHECK(std::none_of(one_short.blocks.begin(), one_short.blocks.end(), [](const llm::ContentBlock& b) {
      return b.text.find("<recent-messages>") != std::string::npos;
    }));

    const int64_t short_frame_tokens = estimate(agent::buildFramedCheckpointBlocks(summary, std::string("[User] new")));
    const int64_t note_overhead = short_frame_tokens - base_tokens - 10;
    const int64_t fallback_limit = base_tokens + note_overhead + 15;
    auto half = agent::buildBudgetedCheckpointFrame(
        summary, {makeUser(std::string(200, 'o')), makeUser("new")}, 1000000, false, false, wide,
        fallback_limit, std::nullopt, price, fileText);
    CHECK(half.shrunk && half.tokens < fallback_limit && half.tokens == short_frame_tokens);
    std::string half_text;
    for (const auto& b : half.blocks) half_text += b.text;
    CHECK(half_text.find("<recent-messages>\n[User] new\n</recent-messages>") != std::string::npos);
    CHECK(half_text.find("oooo") == std::string::npos);

    auto no_shrink = agent::buildBudgetedCheckpointFrame(
        summary, {makeUser("new")}, 1000000, false, false, wide, base_tokens, std::nullopt, price, fileText);
    CHECK(!no_shrink.shrunk && no_shrink.tokens >= base_tokens);
    auto pressure_limit = agent::buildBudgetedCheckpointFrame(
        summary, {}, 1000000, false, false, wide, base_tokens + 100, base_tokens + 2, price, fileText);
    CHECK(pressure_limit.tokens == base_tokens && pressure_limit.shrunk);
  }

  // 范围选择：system 头跳过、已应答终点、未读保留、retainTail 整段尾部、overflow 不保留未读、空 assistant 不算应答。
  {
    auto pushEvent = [](std::vector<compat::SessionEvent>& events, const std::string& type, const llm::Message& message) {
      compat::SessionEvent ev;
      ev.type = type;
      ev.seq = events.size() + 1;
      ev.time_ms = 1000 + static_cast<int64_t>(ev.seq);
      ev.data = llm::messageToJson(message);
      events.push_back(std::move(ev));
    };
    llm::Message system;
    system.role = llm::Message::Role::System;
    system.content.push_back(textBlock("SYSTEM HEAD"));
    std::vector<compat::SessionEvent> simple;
    pushEvent(simple, "system/message", system);
    pushEvent(simple, "user/message", makeUser("q1"));
    pushEvent(simple, "assistant/message", makeAssistant({textBlock("a1")}));
    pushEvent(simple, "user/message", makeUser("unanswered input"));
    auto simple_tm = agent::measureConversationTokens(simple);
    auto simple_range = agent::selectCompactionRange(simple, simple_tm, 0, false);
    CHECK(simple_range && simple_range->start_seq == 2 && simple_range->end_seq == 3);
    CHECK(agent::selectCompactionRange(simple, simple_tm, 0, true) &&
          agent::selectCompactionRange(simple, simple_tm, 0, true)->end_seq == 3);

    auto buildToolConv = [&]() {
      std::vector<compat::SessionEvent> events;
      for (int turn = 1; turn <= 3; ++turn) {
        const std::string id = "call-" + std::to_string(turn);
        pushEvent(events, "user/message", makeUser("request " + std::to_string(turn)));
        pushEvent(events, "assistant/message",
                  makeAssistant({textBlock("calling " + std::to_string(turn)), makeCall(id, "read")}));
        pushEvent(events, "tool/result", makeResult(id, "result " + std::to_string(turn)));
      }
      return events;
    };
    auto conv = buildToolConv();
    auto tm = agent::measureConversationTokens(conv);
    CHECK(tm.nodes.size() == 9);
    auto sum_tokens = [&](size_t from, size_t to) {
      int64_t total = 0;
      for (size_t i = from; i < to; ++i) total += tm.nodes[i].tokens;
      return total;
    };
    auto r1 = agent::selectCompactionRange(conv, tm, 1, false);
    CHECK(r1 && r1->start_seq == 1 && r1->end_seq == 6);
    auto r2 = agent::selectCompactionRange(conv, tm, sum_tokens(6, 9), false);
    CHECK(r2 && r2->end_seq == 6);
    auto r3 = agent::selectCompactionRange(conv, tm, sum_tokens(6, 9) + 1, false);
    CHECK(r3 && r3->end_seq == 3);
    CHECK(!agent::selectCompactionRange(conv, tm, sum_tokens(3, 9) + 1, false).has_value());
    CHECK(!agent::selectCompactionRange(std::vector<compat::SessionEvent>{}, tm, 0, false).has_value());

    auto unread_kept = agent::selectCompactionRange(conv, tm, 0, true);
    CHECK(unread_kept && unread_kept->start_seq == 1 && unread_kept->end_seq == 7);
    auto conf_overflow = agent::selectCompactionRange(conv, tm, 0, false);
    CHECK(conf_overflow && conf_overflow->end_seq == 9);
    auto ru_budget = agent::selectCompactionRange(conv, tm, sum_tokens(7, 9), true);
    CHECK(ru_budget && ru_budget->end_seq == 7);
    auto ru_budget_more = agent::selectCompactionRange(conv, tm, sum_tokens(7, 9) + 1, true);
    CHECK(ru_budget_more && ru_budget_more->end_seq == 6);
    auto conv_plus_input = buildToolConv();
    pushEvent(conv_plus_input, "user/message", makeUser("unanswered input"));
    auto plus_tm = agent::measureConversationTokens(conv_plus_input);
    auto still_unread = agent::selectCompactionRange(conv_plus_input, plus_tm, 0, true);
    CHECK(still_unread && still_unread->end_seq == 7);

    auto with_reader = buildToolConv();
    pushEvent(with_reader, "assistant/message", makeAssistant({textBlock("all three files read")}));
    auto reader_tm = agent::measureConversationTokens(with_reader);
    auto read_range = agent::selectCompactionRange(with_reader, reader_tm, 0, true);
    CHECK(read_range && read_range->end_seq == 10);

    auto with_empty = buildToolConv();
    pushEvent(with_empty, "assistant/message", makeAssistant({}));
    auto empty_tm = agent::measureConversationTokens(with_empty);
    auto empty_pressure = agent::selectCompactionRange(with_empty, empty_tm, 0, true);
    auto empty_over = agent::selectCompactionRange(with_empty, empty_tm, 0, false);
    CHECK(empty_pressure && empty_pressure->end_seq == 7);
    CHECK(empty_over && empty_over->end_seq == 9);
  }

  // 直接驱动一次 B 事务辅助流程：省略节点、摘要 toolResultLimits 实际写入、已读范围外未读输入不进 summary。
  {
    TempDir tmp;
    auto creds = std::make_shared<compat::CredentialStore>(tmp.path);
    auto registry = std::make_shared<llm::ProviderRegistry>(net::createDefaultHttpTransport(), creds);
    auto mock = std::make_shared<MockProvider>();
    std::vector<llm::Message> captured_request;
    mock->steps.push_back([&](const llm::GenerateRequest& req, const llm::ChunkCallback& cb, std::stop_token) {
      captured_request = req.messages;
      cb({llm::StreamChunk::Kind::TextDelta, 100, 0, "SHORT SUMMARY", "", "", std::nullopt, ""});
      cb({llm::StreamChunk::Kind::FinishReason, 120, 0, "", "", "", std::nullopt, "stop"});
      return Result<void>::success();
    });
    registry->registerProvider(mock);
    auto push = [](std::vector<compat::SessionEvent>& events, const std::string& type, const llm::Message& message) {
      compat::SessionEvent ev;
      ev.type = type;
      ev.seq = events.size() + 1;
      ev.time_ms = 1000 + static_cast<int64_t>(ev.seq);
      ev.data = llm::messageToJson(message);
      events.push_back(std::move(ev));
    };
    llm::Message system;
    system.role = llm::Message::Role::System;
    system.content.push_back(textBlock("SYS"));
    std::vector<compat::SessionEvent> events;
    push(events, "system/message", system);
    push(events, "user/message", makeUser("old question"));
    push(events, "assistant/message",
         makeAssistant({textBlock("calling read"), makeCall("call-1", "read", "{}")}));
    push(events, "tool/result", makeResult("call-1", std::string(3000, 'x')));
    push(events, "assistant/message", makeAssistant({textBlock("done")}));
    push(events, "user/message", makeUser("new question"));
    auto tm = agent::measureConversationTokens(events);
    auto range = agent::selectCompactionRange(events, tm, 0, true);
    CHECK(range && range->start_seq == 2 && range->end_seq == 5);
    if (range) {
      agent::CompactionRunOptions options;
      options.keep_unread = true;
      options.retain_tokens = 0;
      options.quote_tokens = 1000;
      options.quote_before_summary = false;
      options.include_failed_tool_calls = true;
      options.summary_tool_result_limits = wide;
      options.omitted_seqs = {2};
      options.tool_result_limits = agent::CompactionToolResultLimits{100, 10, 10};
      auto out = agent::runStreamingLlmCompaction(
          events, *range, options, registry, {"mock", "mock-1", "off", 2048, std::nullopt}, {}, nullptr,
          static_cast<compat::SessionSeq>(events.size() + 1), 2000, std::nullopt, std::nullopt, 2048, std::stop_token{});
      CHECK(out.ok());
      bool saw_pruned_request = false;
      bool saw_old_user = false;
      for (const auto& m : captured_request) {
        for (const auto& b : m.content) {
          if (b.text.find("[... earlier messages omitted ...]") != std::string::npos) saw_old_user = true;
          if (b.text.find("tool result middle pruned") != std::string::npos) saw_pruned_request = true;
        }
      }
      CHECK(saw_pruned_request);
      CHECK(saw_old_user);
      bool saw_summary = false;
      if (out.ok()) {
        for (const auto& ev : out.value()) {
          if (ev.type != "compaction/summary") continue;
          saw_summary = true;
          CHECK(ev.data.contains("omittedSeqs") && ev.data["omittedSeqs"] == nlohmann::json::array({2}));
          CHECK(ev.data.contains("toolResultLimits"));
          CHECK(ev.data["toolResultLimits"].value("thresholdChars", 0) == 100);
          CHECK(ev.data["toolResultLimits"].value("headChars", 0) == 10);
          CHECK(ev.data["toolResultLimits"].value("tailChars", 0) == 10);
          const auto& shadowed = ev.data["shadowedSeqs"];
          CHECK(std::find(shadowed.begin(), shadowed.end(), 6) == shadowed.end());
        }
      }
      CHECK(saw_summary);
    }
  }
}

void testCompactionCSpecAndSummarizer() {
  using namespace dsh;
  compat::ResolvedCompactionPolicy policy;
  policy.headroom_tokens = 65536;
  policy.threshold_ratio = 0.8;
  policy.retain_tail = false;
  auto spec = agent::resolveCompactionSpec(policy, 128000, 2048, 0);
  CHECK(spec.has_value());
  if (spec) {
    CHECK(spec->message_budget_tokens == 125952);
    CHECK(spec->threshold_tokens == 62464);
    CHECK(spec->retain_tokens == 0);
  }
  auto tightened = agent::resolveCompactionSpec(policy, 128000, 2048, 10);
  CHECK(tightened && tightened->threshold_tokens == 10);
  auto not_raised = agent::resolveCompactionSpec(policy, 128000, 2048, 70000);
  CHECK(not_raised && not_raised->threshold_tokens == 62464);
  agent::CompactionSpecError spec_error;
  auto no_pressure_budget = agent::resolveCompactionSpec(policy, 32000, 2048, 0, &spec_error);
  CHECK(!no_pressure_budget.has_value() && !spec_error.message.empty());
  policy.retain_tail = true;
  policy.retain_ratio = 0.16;
  auto retained = agent::resolveCompactionSpec(policy, 128000, 2048, 0);
  CHECK(retained && retained->retain_tokens == 20152 && retained->threshold_tokens == 62464);
  CHECK(llm::fittedOutputCap(65536, 100000, 40000) == 45000);
  CHECK(llm::fittedOutputCap(100, 10, 0) == 7);
  CHECK(llm::fittedOutputCap(100, 11, 1) == 7);
  CHECK(llm::fittedOutputCap(100, 5, 1) == 3);
  CHECK(llm::fittedOutputCap(100, 0, 10) == -8);
  CHECK(llm::fittedOutputCap(100, -1, 10) == -9);
  CHECK(llm::inputBudget(16384, 100000) == 78154);
  CHECK(llm::inputBudget(1, 100000) == 99998);
  CHECK(llm::fittedOutputCap(16384, 100000, 78154) >= 16384);
  // D：HTTP 请求拟合上限的下限/不抬升规则，以及请求估算包含 system_prompt（JS UTF-16 码元）。
  CHECK(llm::fittedRequestCap(65536, 100000, 40000) == 45000);
  CHECK(llm::fittedRequestCap(2048, 100000, 99900) == 1024);
  CHECK(llm::fittedRequestCap(100, 10, 0) == 100);
  CHECK(llm::fittedRequestCap(512, 100000, 40000) == 512);
  {
    llm::GenerateRequest cap_req;
    CHECK(llm::estimateRequestInputTokens(cap_req) == 0);
    cap_req.system_prompt = "four emoji \xF0\x9F\x98\x80\xF0\x9F\x98\x80\xF0\x9F\x98\x80\xF0\x9F\x98\x80";
    // 固定前缀 11 ASCII + 4 个 emoji（UTF-16 8 码元，UTF-8 16 字节）：ceil(19/4)+4=9；若按 UTF-8 会多算。
    CHECK(llm::estimateRequestInputTokens(cap_req) == 9);
  }
  // D：finish_max_tokens 仅进入 accumulator 状态；compactRecords 只在 max-tokens finish 写 reason.maxTokens。
  {
    llm::StreamChunk finish;
    finish.kind = llm::StreamChunk::Kind::FinishReason;
    finish.finish_reason = "length";
    finish.finish_max_tokens = 1024;
    llm::AssistantStreamAccumulator capped;
    capped.push(finish);
    CHECK(capped.finishReason() == "length");
    CHECK(capped.finishMaxTokens().has_value() && *capped.finishMaxTokens() == 1024);
    auto records = capped.compactRecordsJson();
    CHECK(records.size() == 1 && records[0]["chunk"]["type"] == "finish");
    CHECK(records[0]["chunk"]["reason"]["kind"] == "max-tokens");
    CHECK(records[0]["chunk"]["reason"]["maxTokens"] == 1024);

    llm::StreamChunk tool_finish;
    tool_finish.kind = llm::StreamChunk::Kind::FinishReason;
    tool_finish.finish_reason = "tool_calls";
    tool_finish.finish_max_tokens = 1024;
    llm::AssistantStreamAccumulator not_cut;
    not_cut.push(tool_finish);
    CHECK(not_cut.finishMaxTokens().has_value() && *not_cut.finishMaxTokens() == 1024);
    auto tool_records = not_cut.compactRecordsJson();
    CHECK(tool_records.size() == 1 && tool_records[0]["chunk"]["reason"]["kind"] == "tool-calls");
    CHECK(!tool_records[0]["chunk"]["reason"].contains("maxTokens"));

    llm::StreamChunk plain_finish;
    plain_finish.kind = llm::StreamChunk::Kind::FinishReason;
    plain_finish.finish_reason = "stop";
    llm::AssistantStreamAccumulator plain;
    plain.push(plain_finish);
    CHECK(!plain.finishMaxTokens().has_value());
    auto plain_records = plain.compactRecordsJson();
    CHECK(plain_records.size() == 1 && !plain_records[0]["chunk"]["reason"].contains("maxTokens"));
  }

  auto textBlock = [](std::string value) {
    llm::ContentBlock b;
    b.type = llm::ContentBlock::Type::Text;
    b.text = std::move(value);
    return b;
  };
  auto makeUser = [&](std::string value, std::string kind = "user") {
    llm::Message m;
    m.role = llm::Message::Role::User;
    m.source = {{"kind", std::move(kind)}};
    m.content.push_back(textBlock(std::move(value)));
    return m;
  };
  auto makeAssistant = [&](std::vector<llm::ContentBlock> content, std::string provider = "", std::string model = "") {
    llm::Message m;
    m.role = llm::Message::Role::Assistant;
    m.source = {{"kind", "model"}};
    if (!provider.empty()) m.source["provider"] = provider;
    if (!model.empty()) m.source["model"] = model;
    m.content = std::move(content);
    return m;
  };
  auto makeCall = [&](std::string id, std::string name) {
    llm::ContentBlock b;
    b.type = llm::ContentBlock::Type::ToolCall;
    b.tool_call_id = std::move(id);
    b.tool_name = std::move(name);
    b.tool_arguments = "{}";
    return b;
  };
  auto makeResult = [&](std::string id, std::vector<llm::ContentBlock> content) {
    llm::Message m;
    m.role = llm::Message::Role::Tool;
    m.tool_call_id = std::move(id);
    m.content = std::move(content);
    return m;
  };
  auto push = [](std::vector<compat::SessionEvent>& events, const std::string& type, const llm::Message& message) {
    compat::SessionEvent ev;
    ev.type = type;
    ev.seq = events.size() + 1;
    ev.time_ms = 1000 + static_cast<int64_t>(ev.seq);
    ev.data = {{ "message", llm::messageToJson(message) }};
    events.push_back(std::move(ev));
  };
  auto successStep = [](std::string text) -> MockProvider::StepFn {
    return [text = std::move(text)](const llm::GenerateRequest&, const llm::ChunkCallback& cb,
                                    std::stop_token) -> Result<void> {
      cb({llm::StreamChunk::Kind::TextDelta, 1, 0, text, "", "", std::nullopt, ""});
      cb({llm::StreamChunk::Kind::FinishReason, 2, 0, "", "", "", std::nullopt, "stop"});
      return Result<void>::success();
    };
  };
  const llm::ModelSelection fallback{"mock", "mock-1", "off", 2048, std::nullopt};
  const std::string marker = "\n\n[... tool result middle pruned ...]\n\n";

  // 尺寸失败：先 summaryToolResultLimits 裁长工具结果重试一次，写 toolResultLimits。
  {
    TempDir tmp;
    auto creds = std::make_shared<compat::CredentialStore>(tmp.path);
    auto registry = std::make_shared<llm::ProviderRegistry>(net::createDefaultHttpTransport(), creds);
    auto mock = std::make_shared<MockProvider>();
    std::vector<llm::GenerateRequest> captured;
    mock->steps.push_back([&](const llm::GenerateRequest& req, const llm::ChunkCallback&, std::stop_token) {
      captured.push_back(req);
      return Error::make(ErrorDomain::Llm, "CONTEXT_WINDOW_EXCEEDED", "maximum context length exceeded", false);
    });
    mock->steps.push_back([&](const llm::GenerateRequest& req, const llm::ChunkCallback& cb, std::stop_token) {
      captured.push_back(req);
      cb({llm::StreamChunk::Kind::TextDelta, 1, 0, "SHORT SUMMARY", "", "", std::nullopt, ""});
      cb({llm::StreamChunk::Kind::FinishReason, 2, 0, "", "", "", std::nullopt, "stop"});
      return Result<void>::success();
    });
    registry->registerProvider(mock);
    std::vector<compat::SessionEvent> events;
    llm::Message system;
    system.role = llm::Message::Role::System;
    system.content.push_back(textBlock("SYS"));
    push(events, "system/message", system);
    push(events, "user/message", makeUser("old question"));
    push(events, "assistant/message", makeAssistant({textBlock("calling read"), makeCall("call-c", "read")}));
    push(events, "tool/result", makeResult("call-c", {textBlock(std::string(3000, 'x'))}));
    push(events, "assistant/message", makeAssistant({textBlock("done")}));
    auto tm = agent::measureConversationTokens(events);
    auto range = agent::selectCompactionRange(events, tm, 0, true);
    CHECK(range && range->start_seq == 2 && range->end_seq == 5);
    agent::ContextGovConfig cfg;
    cfg.compaction.max_tokens = 4096;
    cfg.compaction.min_summary_tokens = 16;
    cfg.compaction.max_summary_omissions = 0;
    cfg.compaction.summary_limit_threshold_chars = 200;
    cfg.compaction.summary_limit_head_chars = 20;
    cfg.compaction.summary_limit_tail_chars = 10;
    auto opts = agent::makeCompactionRunOptions(cfg.compaction, agent::CompactionTrigger::Pressure, 128000, 2048);
    if (range) {
      auto out = agent::runStreamingLlmCompaction(
          events, *range, opts, registry, fallback, {}, nullptr, static_cast<compat::SessionSeq>(events.size() + 1),
          0, std::nullopt, std::nullopt, 4096, std::stop_token{}, "", "", true, {}, {}, &cfg, nullptr);
      CHECK(out.ok());
      CHECK(captured.size() == 2);
      if (captured.size() == 2) {
        CHECK(captured[0].selection.max_tokens == 4096);
        bool first_has_full = false;
        bool second_has_marker = false;
        for (const auto& m : captured[0].messages) for (const auto& b : m.content) if (b.text.find(std::string(3000, 'x')) != std::string::npos) first_has_full = true;
        for (const auto& m : captured[1].messages) for (const auto& b : m.content) if (b.text.find("tool result middle pruned") != std::string::npos) second_has_marker = true;
        CHECK(first_has_full && second_has_marker);
      }
      if (out.ok()) {
        bool saw_summary = false;
        for (const auto& ev : out.value()) {
          if (ev.type != "compaction/summary") continue;
          saw_summary = true;
          CHECK(ev.data.contains("toolResultLimits"));
          CHECK(ev.data["toolResultLimits"].value("thresholdChars", 0) == 200);
          CHECK(ev.data["toolResultLimits"].value("headChars", 0) == 20);
          CHECK(ev.data["toolResultLimits"].value("tailChars", 0) == 10);
          CHECK(!ev.data.contains("omittedSeqs"));
        }
        CHECK(saw_summary);
      }
    }
  }

  // 本地 too-large（fitted cap < minSummaryTokens）：无 omission 时报 COMPACTION_SUMMARY_TOO_LARGE；一次 omission 后可发送并写 omittedSeqs。
  {
    TempDir tmp;
    auto creds = std::make_shared<compat::CredentialStore>(tmp.path);
    auto registry = std::make_shared<llm::ProviderRegistry>(net::createDefaultHttpTransport(), creds);
    auto mock = std::make_shared<MockProvider>();
    registry->registerProvider(mock);
    std::vector<compat::SessionEvent> events;
    for (int i = 0; i < 4; ++i) {
      push(events, "user/message", makeUser("old prompt " + std::to_string(i)));
      push(events, "assistant/message", makeAssistant({textBlock(std::string(30000, static_cast<char>('a' + i)))}));
    }
    auto tm = agent::measureConversationTokens(events);
    auto range = agent::selectCompactionRange(events, tm, 0, true);
    CHECK(range && range->start_seq == 1 && range->end_seq == 8);
    agent::ContextGovConfig cfg;
    cfg.compaction.max_tokens = 8192;
    cfg.compaction.min_summary_tokens = 4096;
    cfg.compaction.max_summary_omissions = 0;
    const llm::ModelSelection small_sel{"mock", "mock-small", "off", 2048, std::nullopt};
    auto opts = agent::makeCompactionRunOptions(cfg.compaction, agent::CompactionTrigger::Pressure, 32000, 2048);
    if (range) {
      auto too_large = agent::runStreamingLlmCompaction(
          events, *range, opts, registry, small_sel, {}, nullptr, static_cast<compat::SessionSeq>(events.size() + 1),
          0, std::nullopt, std::nullopt, 8192, std::stop_token{}, "", "", true, {}, {}, &cfg, nullptr);
      CHECK(!too_large.ok());
      if (!too_large.ok()) CHECK(too_large.error().code == "COMPACTION_SUMMARY_TOO_LARGE");
      CHECK(mock->call_count == 0);

      cfg.compaction.max_summary_omissions = 2;
      opts = agent::makeCompactionRunOptions(cfg.compaction, agent::CompactionTrigger::Pressure, 32000, 2048);
      mock->steps.push_back(successStep("SHORT SUMMARY"));
      auto shrunk = agent::runStreamingLlmCompaction(
          events, *range, opts, registry, small_sel, {}, nullptr, static_cast<compat::SessionSeq>(events.size() + 1),
          0, std::nullopt, std::nullopt, 8192, std::stop_token{}, "", "", true, {}, {}, &cfg, nullptr);
      CHECK(shrunk.ok());
      CHECK(mock->call_count == 1);
      if (shrunk.ok()) {
        for (const auto& ev : shrunk.value()) {
          if (ev.type != "compaction/summary") continue;
          CHECK(ev.data.contains("omittedSeqs") && !ev.data["omittedSeqs"].empty());
          CHECK(ev.data["omittedSeqs"].size() < 8);
          CHECK(ev.data.value("maxTokens", 0) < 8192 && ev.data.value("maxTokens", 0) >= 4096);
        }
      }
    }
  }

  // 摘要路由回退：目标路由非输入错误时用当前选中模型重试一次；显式 summarization 目标不自动回退。
  {
    TempDir tmp;
    auto creds = std::make_shared<compat::CredentialStore>(tmp.path);
    auto registry = std::make_shared<llm::ProviderRegistry>(net::createDefaultHttpTransport(), creds);
    auto mock = std::make_shared<MockProvider>();
    std::vector<llm::GenerateRequest> captured;
    mock->steps.push_back([&](const llm::GenerateRequest& req, const llm::ChunkCallback&, std::stop_token) {
      captured.push_back(req);
      return Error::make(ErrorDomain::Llm, "SUMMARY_FAILED", "target summary failed", false);
    });
    mock->steps.push_back([&](const llm::GenerateRequest& req, const llm::ChunkCallback& cb, std::stop_token) {
      captured.push_back(req);
      cb({llm::StreamChunk::Kind::TextDelta, 1, 0, "FALLBACK SUMMARY", "", "", std::nullopt, ""});
      cb({llm::StreamChunk::Kind::FinishReason, 2, 0, "", "", "", std::nullopt, "stop"});
      return Result<void>::success();
    });
    registry->registerProvider(mock);
    std::vector<compat::SessionEvent> events;
    push(events, "user/message", makeUser("question for fallback"));
    push(events, "assistant/message", makeAssistant({textBlock(std::string(8000, 'a'))}, "mock", "mock-small"));
    auto tm = agent::measureConversationTokens(events);
    auto range = agent::selectCompactionRange(events, tm, 0, true);
    CHECK(range.has_value());
    agent::ContextGovConfig cfg;
    auto opts = agent::makeCompactionRunOptions(cfg.compaction, agent::CompactionTrigger::Pressure, 128000, 2048);
    if (range) {
      auto out = agent::runStreamingLlmCompaction(
          events, *range, opts, registry, fallback, {}, nullptr, static_cast<compat::SessionSeq>(events.size() + 1),
          0, std::nullopt, std::nullopt, 4096, std::stop_token{}, "", "", true, {}, {}, &cfg, &fallback);
      CHECK(out.ok());
      CHECK(captured.size() == 2);
      if (captured.size() == 2) {
        CHECK(captured[0].selection.model == "mock-small");
        CHECK(captured[1].selection.model == "mock-1");
      }
      if (out.ok()) {
        bool saw = false;
        for (const auto& ev : out.value()) {
          if (ev.type != "compaction/summary") continue;
          saw = true;
          CHECK(ev.data.value("provider", std::string{}) == "mock");
          CHECK(ev.data.value("model", std::string{}) == "mock-1");
        }
        CHECK(saw);
      }
    }
    // 显式目标 mock-1：仅一次尝试，失败后不自动回退。
    captured.clear();
    mock->call_count = 0;
    mock->steps.clear();
    mock->steps.push_back([&](const llm::GenerateRequest& req, const llm::ChunkCallback&, std::stop_token) {
      captured.push_back(req);
      return Error::make(ErrorDomain::Llm, "SUMMARY_FAILED", "explicit target summary failed", false);
    });
    agent::ContextGovConfig explicit_cfg;
    explicit_cfg.compaction.summarization_provider = "mock";
    explicit_cfg.compaction.summarization_model = "mock-1";
    opts = agent::makeCompactionRunOptions(explicit_cfg.compaction, agent::CompactionTrigger::Pressure, 128000, 2048);
    if (range) {
      auto out = agent::runStreamingLlmCompaction(
          events, *range, opts, registry, fallback, {}, nullptr, static_cast<compat::SessionSeq>(events.size() + 1),
          0, std::nullopt, std::nullopt, 4096, std::stop_token{}, "", "", true, {}, {}, &explicit_cfg, &fallback);
      CHECK(!out.ok());
      CHECK(captured.size() == 1);
      if (!captured.empty()) CHECK(captured[0].selection.model == "mock-1");
    }
  }

  // 多次 maxSummaryOmissions：连续尺寸失败逐次按最旧前缀省略，保留较新节点并有序写 omittedSeqs。
  {
    TempDir tmp;
    auto creds = std::make_shared<compat::CredentialStore>(tmp.path);
    auto registry = std::make_shared<llm::ProviderRegistry>(net::createDefaultHttpTransport(), creds);
    auto mock = std::make_shared<MockProvider>();
    std::vector<llm::GenerateRequest> captured;
    auto push_request = [&](const llm::GenerateRequest& req) { captured.push_back(req); };
    auto overflow_summary = [&](const llm::GenerateRequest& req, const llm::ChunkCallback&, std::stop_token) {
      push_request(req);
      return Error::make(ErrorDomain::Llm, "CONTEXT_WINDOW_EXCEEDED", "maximum context length exceeded", false);
    };
    mock->steps.push_back(overflow_summary);
    mock->steps.push_back(overflow_summary);
    mock->steps.push_back([&](const llm::GenerateRequest& req, const llm::ChunkCallback& cb, std::stop_token) {
      push_request(req);
      cb({llm::StreamChunk::Kind::TextDelta, 1, 0, "MULTI OMIT SUMMARY", "", "", std::nullopt, ""});
      cb({llm::StreamChunk::Kind::FinishReason, 2, 0, "", "", "", std::nullopt, "stop"});
      return Result<void>::success();
    });
    registry->registerProvider(mock);
    std::vector<compat::SessionEvent> events;
    push(events, "user/message", makeUser("u1"));
    push(events, "assistant/message", makeAssistant({textBlock(std::string(4000, 'a'))}));
    push(events, "user/message", makeUser("u2"));
    push(events, "assistant/message", makeAssistant({textBlock(std::string(2000, 'b'))}));
    push(events, "user/message", makeUser("u3"));
    push(events, "assistant/message", makeAssistant({textBlock(std::string(1000, 'c'))}));
    push(events, "user/message", makeUser("u4"));
    push(events, "assistant/message", makeAssistant({textBlock(std::string(500, 'd'))}));
    auto tm = agent::measureConversationTokens(events);
    auto range = agent::selectCompactionRange(events, tm, 0, true);
    CHECK(range && range->start_seq == 1 && range->end_seq == 8);
    agent::ContextGovConfig cfg;
    cfg.compaction.max_summary_omissions = 2;
    auto opts = agent::makeCompactionRunOptions(cfg.compaction, agent::CompactionTrigger::Pressure, 128000, 2048);
    if (range) {
      auto out = agent::runStreamingLlmCompaction(
          events, *range, opts, registry, fallback, {}, nullptr, static_cast<compat::SessionSeq>(events.size() + 1),
          0, std::nullopt, std::nullopt, 4096, std::stop_token{}, "", "", true, {}, {}, &cfg, nullptr);
      CHECK(out.ok());
      CHECK(captured.size() == 3);
      if (captured.size() == 3) {
        CHECK(captured[0].messages.size() > captured[1].messages.size());
        CHECK(captured[1].messages.size() > captured[2].messages.size());
        auto has_text = [](const llm::GenerateRequest& req, const std::string& text) {
          for (const auto& m : req.messages) for (const auto& b : m.content) if (b.text == text) return true;
          return false;
        };
        CHECK(!has_text(captured[1], "u1") && has_text(captured[1], "u2"));
        CHECK(has_text(captured[2], "u3"));
      }
      if (out.ok()) {
        bool saw = false;
        for (const auto& ev : out.value()) {
          if (ev.type != "compaction/summary") continue;
          saw = true;
          CHECK(ev.data.contains("omittedSeqs"));
          if (ev.data.contains("omittedSeqs")) CHECK(ev.data["omittedSeqs"] == nlohmann::json::array({1, 2, 3, 4}));
        }
        CHECK(saw);
      }
    }
  }

  // OMISSION_NOTE：省略最旧 user 后最前剩余节点是 assistant，摘要请求前置省略说明。
  {
    TempDir tmp;
    auto creds = std::make_shared<compat::CredentialStore>(tmp.path);
    auto registry = std::make_shared<llm::ProviderRegistry>(net::createDefaultHttpTransport(), creds);
    auto mock = std::make_shared<MockProvider>();
    std::vector<llm::GenerateRequest> captured;
    mock->steps.push_back([&](const llm::GenerateRequest& req, const llm::ChunkCallback&, std::stop_token) {
      captured.push_back(req);
      return Error::make(ErrorDomain::Llm, "CONTEXT_WINDOW_EXCEEDED", "maximum context length exceeded", false);
    });
    mock->steps.push_back([&](const llm::GenerateRequest& req, const llm::ChunkCallback& cb, std::stop_token) {
      captured.push_back(req);
      cb({llm::StreamChunk::Kind::TextDelta, 1, 0, "NOTE SUMMARY", "", "", std::nullopt, ""});
      cb({llm::StreamChunk::Kind::FinishReason, 2, 0, "", "", "", std::nullopt, "stop"});
      return Result<void>::success();
    });
    registry->registerProvider(mock);
    std::vector<compat::SessionEvent> events;
    push(events, "user/message", makeUser(std::string(6000, 'x')));
    push(events, "assistant/message", makeAssistant({textBlock("a1")}));
    push(events, "user/message", makeUser("u2"));
    push(events, "assistant/message", makeAssistant({textBlock(std::string(800, 'y'))}));
    auto tm = agent::measureConversationTokens(events);
    auto range = agent::selectCompactionRange(events, tm, 0, true);
    CHECK(range && range->start_seq == 1 && range->end_seq == 4);
    agent::ContextGovConfig cfg;
    cfg.compaction.max_summary_omissions = 1;
    auto opts = agent::makeCompactionRunOptions(cfg.compaction, agent::CompactionTrigger::Pressure, 128000, 2048);
    if (range) {
      auto out = agent::runStreamingLlmCompaction(
          events, *range, opts, registry, fallback, {}, nullptr, static_cast<compat::SessionSeq>(events.size() + 1),
          0, std::nullopt, std::nullopt, 4096, std::stop_token{}, "", "", true, {}, {}, &cfg, nullptr);
      CHECK(out.ok());
      CHECK(captured.size() == 2);
      if (captured.size() == 2) {
        CHECK(captured[1].messages.size() >= 3);
        if (!captured[1].messages.empty()) {
          CHECK(captured[1].messages.front().role == llm::Message::Role::User);
          CHECK(!captured[1].messages.front().content.empty());
          CHECK(captured[1].messages.front().content[0].text.find("earlier messages omitted") != std::string::npos);
        }
        if (captured[1].messages.size() >= 2) CHECK(captured[1].messages[1].role == llm::Message::Role::Assistant);
      }
    }
  }

  // 保留首个 checkpoint；省略前缀必须工具对平衡（不能只省 tool call 留下 result）。
  {
    TempDir tmp;
    auto creds = std::make_shared<compat::CredentialStore>(tmp.path);
    auto registry = std::make_shared<llm::ProviderRegistry>(net::createDefaultHttpTransport(), creds);
    auto mock = std::make_shared<MockProvider>();
    std::vector<llm::GenerateRequest> captured;
    mock->steps.push_back([&](const llm::GenerateRequest& req, const llm::ChunkCallback&, std::stop_token) {
      captured.push_back(req);
      return Error::make(ErrorDomain::Llm, "CONTEXT_WINDOW_EXCEEDED", "maximum context length exceeded", false);
    });
    mock->steps.push_back([&](const llm::GenerateRequest& req, const llm::ChunkCallback& cb, std::stop_token) {
      captured.push_back(req);
      cb({llm::StreamChunk::Kind::TextDelta, 1, 0, "BALANCED SUMMARY", "", "", std::nullopt, ""});
      cb({llm::StreamChunk::Kind::FinishReason, 2, 0, "", "", "", std::nullopt, "stop"});
      return Result<void>::success();
    });
    registry->registerProvider(mock);
    std::vector<compat::SessionEvent> events;
    llm::Message checkpoint;
    checkpoint.role = llm::Message::Role::User;
    checkpoint.source = {{"kind", "compact-checkpoint"}};
    checkpoint.content.push_back(textBlock("OLD CHECKPOINT"));
    push(events, "user/message", checkpoint);
    push(events, "assistant/message", makeAssistant({textBlock(std::string(400, 'a'))}));
    push(events, "user/message", makeUser("u"));
    push(events, "assistant/message", makeAssistant({makeCall("call-p", "read")}));
    push(events, "tool/result", makeResult("call-p", {textBlock("ok")}));
    push(events, "assistant/message", makeAssistant({textBlock(std::string(360, 'z'))}));
    auto tm = agent::measureConversationTokens(events);
    auto range = agent::selectCompactionRange(events, tm, 0, true);
    CHECK(range && range->start_seq == 1 && range->end_seq == 6);
    agent::ContextGovConfig cfg;
    cfg.compaction.max_summary_omissions = 1;
    auto opts = agent::makeCompactionRunOptions(cfg.compaction, agent::CompactionTrigger::Pressure, 128000, 2048);
    if (range) {
      auto out = agent::runStreamingLlmCompaction(
          events, *range, opts, registry, fallback, {}, nullptr, static_cast<compat::SessionSeq>(events.size() + 1),
          0, std::nullopt, std::nullopt, 4096, std::stop_token{}, "", "", true, {}, {}, &cfg, nullptr);
      CHECK(out.ok());
      CHECK(captured.size() == 2);
      if (captured.size() == 2) {
        bool has_tool_message = false;
        bool has_checkpoint = false;
        for (const auto& m : captured[1].messages) {
          if (m.role == llm::Message::Role::Tool) has_tool_message = true;
          for (const auto& b : m.content) if (b.text == "OLD CHECKPOINT") has_checkpoint = true;
        }
        CHECK(!has_tool_message && has_checkpoint);
      }
      if (out.ok()) {
        bool saw = false;
        for (const auto& ev : out.value()) {
          if (ev.type != "compaction/summary") continue;
          saw = true;
          CHECK(ev.data.contains("omittedSeqs"));
          if (ev.data.contains("omittedSeqs")) {
            const auto& omitted = ev.data["omittedSeqs"];
            CHECK(omitted == nlohmann::json::array({2, 3, 4, 5}));
            for (const auto& seq : omitted) CHECK(seq != 1);
          }
        }
        CHECK(saw);
      }
    }
  }
}

void testBuildToolResultPruneEventsB() {
  using namespace dsh;
  auto textBlock = [](std::string value) {
    llm::ContentBlock b;
    b.type = llm::ContentBlock::Type::Text;
    b.text = std::move(value);
    return b;
  };
  auto makeCall = [&](std::string id, std::string name) {
    llm::ContentBlock b;
    b.type = llm::ContentBlock::Type::ToolCall;
    b.tool_call_id = std::move(id);
    b.tool_name = std::move(name);
    b.tool_arguments = "{}";
    return b;
  };
  auto makeResult = [&](std::string id, std::vector<llm::ContentBlock> content) {
    llm::Message m;
    m.role = llm::Message::Role::Tool;
    m.tool_call_id = std::move(id);
    m.content = std::move(content);
    return m;
  };
  auto makeUser = [&](std::string value) {
    llm::Message m;
    m.role = llm::Message::Role::User;
    m.source = {{"kind", "user"}};
    m.content.push_back(textBlock(std::move(value)));
    return m;
  };
  auto makeAssistant = [&](std::string id) {
    llm::Message m;
    m.role = llm::Message::Role::Assistant;
    m.source = {{"kind", "model"}};
    m.content.push_back(textBlock("calling bash"));
    m.content.push_back(makeCall(id, "bash"));
    return m;
  };
  auto push = [](std::vector<compat::SessionEvent>& events, const std::string& type, const llm::Message& message) {
    compat::SessionEvent ev;
    ev.type = type;
    ev.seq = events.size() + 1;
    ev.time_ms = 1000 + static_cast<int64_t>(ev.seq);
    ev.data = llm::messageToJson(message);
    events.push_back(std::move(ev));
  };
  const std::string marker = "\n\n[... tool result middle pruned ...]\n\n";
  CHECK(utf::countCodePoints(marker) == 39);

  // 6 个工具结果全部进入全 surface（旧 keep_tail 路径会跳过尾部结果）；同时验证 prune+replace 成对、callId 保留、39 码点 marker。
  agent::ContextGovConfig cfg;
  cfg.retain_recent_tokens = 20000;
  cfg.prune_threshold_chars = 80;
  cfg.prune_head_chars = 20;
  cfg.prune_tail_chars = 10;
  const std::string long_text = "HEAD" + std::string(200, 'x') + "TAIL";
  std::vector<compat::SessionEvent> events;
  std::vector<compat::SessionSeq> result_seqs;
  for (int i = 0; i < 6; ++i) {
    const std::string id = "call_prune_" + std::to_string(i);
    push(events, "user/message", makeUser("request " + std::to_string(i)));
    push(events, "assistant/message", makeAssistant(id));
    push(events, "tool/result", makeResult(id, {textBlock(long_text)}));
    result_seqs.push_back(events.back().seq);
  }
  auto prunes = agent::buildToolResultPruneEvents(events, 100, 5000, cfg);
  CHECK(prunes.size() == 12);
  if (prunes.size() == 12) {
    for (int i = 0; i < 6; ++i) {
      const auto& prune = prunes[2 * i];
      const auto& replaced = prunes[2 * i + 1];
      CHECK(prune.type == "compaction/prune");
      CHECK(prune.data["shadowedSeqs"] == nlohmann::json::array({result_seqs[i]}));
      CHECK(prune.data["shadowedRange"]["start"] == result_seqs[i] && prune.data["shadowedRange"]["end"] == result_seqs[i]);
      CHECK(replaced.type == "tool/result");
      CHECK(replaced.seq == prune.seq + 1);
      CHECK(std::holds_alternative<compat::SurfaceReplace>(replaced.surface_op));
      if (std::holds_alternative<compat::SurfaceReplace>(replaced.surface_op)) {
        const auto& span = std::get<compat::SurfaceReplace>(replaced.surface_op);
        CHECK(span.start_seq == result_seqs[i] && span.end_seq == result_seqs[i]);
      }
      CHECK(replaced.data.contains("message") && replaced.data["message"].is_object());
      CHECK(replaced.data["message"].value("toolCallId", std::string{}) == "call_prune_" + std::to_string(i));
      CHECK(replaced.data["message"].contains("content") && replaced.data["message"]["content"].size() == 1);
      if (replaced.data.contains("message") && replaced.data["message"].contains("content") &&
          !replaced.data["message"]["content"].empty()) {
        const auto& text = replaced.data["message"]["content"][0]["text"].get<std::string>();
        CHECK(text.find(marker) != std::string::npos);
        CHECK(utf::countCodePoints(text) == 20 + 39 + 10);
        CHECK(text.substr(0, 20) == long_text.substr(0, 20));
        CHECK(text.substr(text.size() - 10) == long_text.substr(long_text.size() - 10));
        CHECK(text.find(std::string(200, 'x')) == std::string::npos);
      }
    }
  }

  // 跨文本块结果：总码点切、marker 只出现一次、非文本块保留、尾部块保留。
  agent::ContextGovConfig cross_cfg;
  cross_cfg.prune_threshold_chars = 200;
  cross_cfg.prune_head_chars = 50;
  cross_cfg.prune_tail_chars = 30;
  llm::ContentBlock image;
  image.type = llm::ContentBlock::Type::Image;
  image.file_name = "pic.png";
  image.image_hash = "sha256:aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa";
  std::vector<compat::SessionEvent> cross_events;
  push(cross_events, "assistant/message", makeAssistant("call_cross"));
  push(cross_events, "tool/result", makeResult("call_cross", {textBlock(std::string(100, 'A')), image,
                                                               textBlock(std::string(100, 'B')), textBlock(std::string(100, 'C'))}));
  auto cross_out = agent::buildToolResultPruneEvents(cross_events, 10, 5000, cross_cfg);
  CHECK(cross_out.size() == 2);
  if (cross_out.size() == 2) {
    CHECK(cross_out[1].type == "tool/result");
    CHECK(cross_out[1].surface_op.index() == 2);
    const auto& content = cross_out[1].data["message"]["content"];
    CHECK(content.is_array() && content.size() == 3);
    if (content.is_array() && content.size() == 3) {
      const std::string first = content[0]["text"].get<std::string>();
      CHECK(first == std::string(50, 'A') + marker);
      CHECK(content[1]["type"] == "image");
      CHECK(content[1]["attachment"]["name"] == "pic.png");
      CHECK(content[2]["text"].get<std::string>() == std::string(30, 'C'));
      CHECK(first.find("BBBB") == std::string::npos && content[2]["text"].get<std::string>().find("BBBB") == std::string::npos);
    }
    CHECK(cross_out[1].data["message"].value("toolCallId", std::string{}) == "call_cross");
  }
}


void testWorkspaceV3StorageAndRegistry() {
  using namespace dsh;
  using Json = nlohmann::json;
  auto u8 = [](const std::filesystem::path& p) {
    return dsh::utf::wideToUtf8(p.wstring());
  };
  auto writeText = [](const std::filesystem::path& p, const std::string& s) {
    std::filesystem::create_directories(p.parent_path());
    std::ofstream out(p, std::ios::binary | std::ios::trunc); out.write(s.data(), (std::streamsize)s.size());
  };
  auto readText = [](const std::filesystem::path& p) {
    std::ifstream in(p, std::ios::binary); std::ostringstream ss; ss << in.rdbuf(); return ss.str();
  };
  auto writeJson = [&](const std::filesystem::path& p, const Json& j) { writeText(p, j.dump(2) + "\n"); };
  auto backupCount = [](const std::filesystem::path& home) {
    size_t n = 0; const auto root = home / "backups" / "wp25";
    std::error_code ec; if (std::filesystem::exists(root, ec))
      for (const auto& entry : std::filesystem::recursive_directory_iterator(root, ec)) { if (entry.is_regular_file()) ++n; }
    return n;
  };
  auto makeWork = [&](const std::string& title,
                      std::vector<std::string> sids, const std::string& created, const std::string& updated) {
    Json r = Json::object(); r["title"] = title; r["sessionIds"] = sids; r["createdAt"] = created; r["updatedAt"] = updated;
    return r;
  };

  // W-M1/W-M2：v2→v3 自动备份/严格 schema/幂等不改写。
  {
    TempDir h; const auto storages = h.path / "storages"; const auto file = storages / "workspace.json";
    const std::string pathA = u8(h.path / "gone-alpha"), pathB = u8(h.path / "gone-beta");
    Json v2 = Json::object();
    v2["unit"] = {{"name", "workspace"}, {"version", 2}};
    v2["global"] = {{"initialized", true}, {"defaultWorkspaceId", "ws-a"},
                    {"workspaceIds", {"ws-a", "ws-b"}}, {"archivedSessionIds", {"s-arch"}},
                    {"pinnedSessionIds", {"s-pin", "s-pin2"}}};
    Json ra = makeWork("工作 A", {"s1", "s2"}, "2026-01-01T00:00:00.000Z", "2026-01-02T00:00:00.000Z");
    ra["path"] = pathA; ra["rawFlag"] = true; ra["nestedRaw"] = {{"x", 1}};
    Json rb = makeWork("B", {}, "2026-02-01T00:00:00.000Z", "2026-02-02T00:00:00.000Z");
    rb["path"] = pathB; rb["legacySort"] = 5;
    v2["tables"] = {{"workspaces", {{"ws-a", ra}, {"ws-b", rb}}}};
    const std::string original = v2.dump(2) + "\n"; writeText(file, original);
    compat::WorkspaceStore store(storages); compat::WorkspaceMigrationReport rep;
    auto loaded = store.load(&rep); CHECK(loaded.ok());
    if (loaded.ok()) {
      const auto& snap = loaded.value();
      CHECK(rep.migrated && rep.from_version == 2 && rep.discarded_unknown_fields == 3);
      CHECK(rep.discarded_unknown_keys.size() == 3 &&
            std::find(rep.discarded_unknown_keys.begin(), rep.discarded_unknown_keys.end(), "rawFlag") != rep.discarded_unknown_keys.end() &&
            std::find(rep.discarded_unknown_keys.begin(), rep.discarded_unknown_keys.end(), "nestedRaw") != rep.discarded_unknown_keys.end() &&
            std::find(rep.discarded_unknown_keys.begin(), rep.discarded_unknown_keys.end(), "legacySort") != rep.discarded_unknown_keys.end());
      CHECK(snap.initialized && snap.default_workspace_id == "ws-a");
      CHECK(snap.workspace_ids == std::vector<std::string>({"ws-a", "ws-b"}));
      CHECK(snap.archived_session_ids == std::vector<std::string>({"s-arch"}));
      CHECK(snap.pinned_session_ids == std::vector<std::string>({"s-pin", "s-pin2"}));
      CHECK(snap.workspaces.size() == 2 && snap.environments.size() == 2);
      const auto& a = snap.workspaces.at("ws-a"); const auto& b = snap.workspaces.at("ws-b");
      CHECK(a.title == "工作 A" && b.title == "B");
      CHECK(a.session_ids == std::vector<std::string>({"s1", "s2"}) && b.session_ids.empty());
      CHECK(a.created_at_iso == "2026-01-01T00:00:00.000Z" && a.updated_at_iso == "2026-01-02T00:00:00.000Z");
      CHECK(b.created_at_iso == "2026-02-01T00:00:00.000Z" && b.updated_at_iso == "2026-02-02T00:00:00.000Z");
      CHECK(a.default_environment_id.rfind("env-", 0) == 0 && b.default_environment_id.rfind("env-", 0) == 0);
      CHECK(a.default_environment_id != b.default_environment_id && a.path == pathA && b.path == pathB);
      const auto& ea = snap.environments.at(a.default_environment_id); const auto& eb = snap.environments.at(b.default_environment_id);
      CHECK(ea.resources.size() == 1 && ea.resources[0].kind == "dir" && ea.resources[0].path == pathA);
      CHECK(eb.resources.size() == 1 && eb.resources[0].path == pathB);
      CHECK(ea.created_at_iso == a.created_at_iso && ea.updated_at_iso == a.created_at_iso);
      CHECK(eb.created_at_iso == b.created_at_iso && eb.updated_at_iso == b.created_at_iso);
      CHECK(ea.updated_at_iso != a.updated_at_iso && eb.updated_at_iso != b.updated_at_iso);
      const std::string backups = u8(rep.backup_path);
      CHECK(rep.backup_path.filename() == "workspace.unit-v2.json");
      CHECK(backups.find("backups\\wp25\\") != std::string::npos || backups.find("backups/wp25/") != std::string::npos);
      CHECK(readText(rep.backup_path) == original && rep.backup_sha256 == crypto::sha256Hex(original));
      CHECK(rep.backup_sha256 == crypto::sha256Hex(readText(rep.backup_path)));
      const std::string migratedText = readText(file); const auto migrated = Json::parse(migratedText);
      if (const char* sampleOut = std::getenv("DSH_WP25_SAMPLE_OUT")) writeText(std::filesystem::path(sampleOut), migratedText);
      // 旧 DSH-N 的 load 边界等价断言：旧期望 version=2/compatible={1} 读新 v3 被拒且不写。
      auto oldReader = compat::loadSingleJsonUnit(storages, "workspace", 2, {1});
      CHECK(!oldReader.ok() && oldReader.error().code == "VERSION_MISMATCH");
      CHECK(oldReader.error().message.find("version 3") != std::string::npos);
      CHECK(readText(file) == migratedText);
      CHECK(migrated["unit"]["version"] == 3);
      CHECK(migrated["tables"]["workspaces"]["ws-a"].contains("defaultEnvironmentId"));
      CHECK(!migrated["tables"]["workspaces"]["ws-a"].contains("path"));
      CHECK(!migrated["tables"]["workspaces"]["ws-a"].contains("rawFlag"));
      CHECK(!migrated["tables"]["workspaces"]["ws-a"].contains("nestedRaw"));
      CHECK(!migrated["tables"]["workspaces"]["ws-b"].contains("legacySort"));
      CHECK(migrated["tables"]["workspaces"]["ws-a"].size() == 5);
      CHECK(migrated["tables"]["environments"].size() == 2);
      CHECK(migrated["global"].size() == 5);
      const auto mtime = std::filesystem::last_write_time(file);
      const size_t backupsBefore = backupCount(h.path);
      for (int i = 0; i < 2; ++i) {
        compat::WorkspaceMigrationReport again; auto l2 = store.load(&again);
        CHECK(l2.ok() && !again.migrated && again.discarded_unknown_fields == 0);
        if (l2.ok()) {
          CHECK(l2.value().environments.size() == 2 && l2.value().workspace_ids == snap.workspace_ids);
          CHECK(l2.value().workspaces.at("ws-a").default_environment_id == a.default_environment_id);
        }
        CHECK(readText(file) == migratedText);
        CHECK(std::filesystem::last_write_time(file) == mtime);
        CHECK(backupCount(h.path) == backupsBefore && backupsBefore == 1);
      }
    }
  }

  // W-M3：上游形状 v3（同目录两 ws、双资源环境、default 指向已删、缺省 session 集合）。
  {
    TempDir h; const auto storages = h.path / "storages"; const auto file = storages / "workspace.json";
    const auto dirA = h.path / "same-dir"; std::filesystem::create_directories(dirA);
    const std::string main = u8(dirA), missing = u8(h.path / "missing-second");
    Json v3 = Json::object(); v3["unit"] = {{"name", "workspace"}, {"version", 3}};
    v3["global"] = {{"initialized", true}, {"defaultWorkspaceId", "deleted-ws"}, {"workspaceIds", {"w1", "w2"}}};
    v3["tables"] = Json::object();
    v3["tables"]["workspaces"] = Json::object();
    v3["tables"]["workspaces"]["w1"] = {{"title", "one"}, {"defaultEnvironmentId", "env-one"},
      {"sessionIds", {"s1"}}, {"createdAt", "2026-03-01T00:00:00.000Z"}, {"updatedAt", "2026-03-01T00:00:00.000Z"}};
    v3["tables"]["workspaces"]["w2"] = {{"title", "two"}, {"defaultEnvironmentId", "env-two"},
      {"sessionIds", Json::array()}, {"createdAt", "2026-03-01T00:00:00.000Z"}, {"updatedAt", "2026-03-01T00:00:00.000Z"}};
    v3["tables"]["environments"] = Json::object();
    v3["tables"]["environments"]["env-one"] = {{"resources", {{{"kind", "dir"}, {"path", main}}, {{"kind", "dir"}, {"path", missing}}}},
      {"createdAt", "2026-03-01T00:00:00.000Z"}, {"updatedAt", "2026-03-01T00:00:00.000Z"}};
    v3["tables"]["environments"]["env-two"] = {{"resources", {{{"kind", "dir"}, {"path", main}}}},
      {"createdAt", "2026-03-01T00:00:00.000Z"}, {"updatedAt", "2026-03-01T00:00:00.000Z"}};
    writeJson(file, v3); const std::string raw = readText(file); const auto mtime = std::filesystem::last_write_time(file);
    compat::WorkspaceStore store(storages); compat::WorkspaceMigrationReport rep; auto loaded = store.load(&rep);
    CHECK(loaded.ok() && !rep.migrated && backupCount(h.path) == 0);
    CHECK(readText(file) == raw && std::filesystem::last_write_time(file) == mtime);
    if (loaded.ok()) {
      CHECK(loaded.value().default_workspace_id == "deleted-ws");
      CHECK(loaded.value().workspaces.size() == 2 && loaded.value().environments.size() == 2);
      CHECK(loaded.value().workspaces.at("w1").default_environment_id == "env-one");
      CHECK(loaded.value().environments.at("env-one").resources.size() == 2);
      CHECK(loaded.value().workspaces.at("w1").path == main && loaded.value().workspaces.at("w2").path == main);
    }
    agent::WorkspaceRegistry reg(h.path); CHECK(reg.open().ok());
    CHECK(readText(file) == raw && std::filesystem::last_write_time(file) == mtime);
    auto snap = reg.snapshot(); CHECK(snap->workspaces.size() == 2 && snap->environments.size() == 2);
    auto both = reg.findByMainDirectory(main);
    CHECK(both.size() == 2 && both[0].id == "w1" && both[1].id == "w2");
    auto reused = reg.create(main, "ignored");
    CHECK(reused.ok() && reused.value().id == "w1" && reused.value().title == "one");
    CHECK(readText(file) == raw && std::filesystem::last_write_time(file) == mtime);
    auto checked = reg.checkResources({{"dir", main}, {"dir", missing}, {"dir", "ssh://host/abs"}});
    CHECK(checked.ok()); CHECK(checked.value().unavailable == std::vector<std::string>({missing}));
    CHECK(checked.value().items.size() == 3 && !checked.value().items[2].local);
    // updateEnvironment 已存缺失目录原地保留、不重新 stat；新增目录才要求 canonical。
    auto missingEnvUpdate = reg.updateEnvironment("env-one", {{"dir", main}, {"dir", missing}});
    CHECK(missingEnvUpdate.ok() && missingEnvUpdate.value().resources.size() == 2 &&
          missingEnvUpdate.value().resources[0].path == main && missingEnvUpdate.value().resources[1].path == missing);
    CHECK(reg.snapshot()->environments.at("env-one").resources[1].path == missing);
  }

  // W-M4：new 对 v1/0/4 一律拒读，不改字节/不备份；v1 文案提示先升级到 v2。
  {
    for (int version : {1, 0, 4}) {
      TempDir h; const auto storages = h.path / "storages"; const auto file = storages / "workspace.json";
      Json bad = Json::object(); bad["unit"] = {{"name", "workspace"}, {"version", version}};
      bad["global"] = {{"initialized", true}, {"workspaceIds", Json::array()}}; bad["tables"] = Json::object();
      writeJson(file, bad); const std::string raw = readText(file);
      compat::WorkspaceStore store(storages); auto loaded = store.load();
      CHECK(!loaded.ok() && loaded.error().code == "VERSION_MISMATCH");
      CHECK(loaded.error().message.find(std::to_string(version)) != std::string::npos);
      if (version == 1) { CHECK(loaded.error().message.find("v1") != std::string::npos && loaded.error().message.find("v2") != std::string::npos &&
                                loaded.error().message.find("upgrade") != std::string::npos); }
      CHECK(readText(file) == raw && backupCount(h.path) == 0);
      agent::WorkspaceRegistry reg(h.path); CHECK(!reg.open().ok()); CHECK(!reg.isOpen());
      CHECK(reg.snapshot()->ordered_workspace_ids.empty() && !reg.snapshot()->initialized);
      CHECK(reg.rename("x", "y").error().code == "WORKSPACE_REGISTRY_NOT_OPENED");
      CHECK(!reg.open().ok() && readText(file) == raw && backupCount(h.path) == 0);
    }
  }

  // W-M5：坏 v3 fail-closed（不发布快照、不自动删、无写）；缺环境/悬空/重复/坏 JSON。
  auto expectV3Rejected = [&](const Json& badDoc, const std::string& needle) {
    TempDir h; const auto storages = h.path / "storages"; const auto file = storages / "workspace.json";
    writeJson(file, badDoc); const std::string raw = readText(file);
    compat::WorkspaceStore store(storages); auto loaded = store.load();
    CHECK(!loaded.ok()); CHECK(loaded.error().message.find(needle) != std::string::npos);
    CHECK(loaded.error().message.find("workspace.json") != std::string::npos);
    CHECK(readText(file) == raw && backupCount(h.path) == 0);
    agent::WorkspaceRegistry reg(h.path); CHECK(!reg.open().ok()); CHECK(!reg.snapshot()->initialized);
    CHECK(readText(file) == raw);
  };
  {
    Json base = Json::object(); base["unit"] = {{"name", "workspace"}, {"version", 3}};
    base["global"] = {{"initialized", true}, {"workspaceIds", {"w1"}}};
    base["tables"] = Json::object();
    base["tables"]["workspaces"] = {{"w1", {{"title", "t"}, {"defaultEnvironmentId", "env-missing"}, {"sessionIds", Json::array()},
      {"createdAt", "2026-01-01T00:00:00.000Z"}, {"updatedAt", "2026-01-01T00:00:00.000Z"}}}};
    base["tables"]["environments"] = Json::object();
    expectV3Rejected(base, "env-missing");
    Json dup = base; dup["tables"]["environments"]["env-other"] = {{"resources", {{{"kind", "dir"}, {"path", "/x"}}}}, {"createdAt", "x"}, {"updatedAt", "x"}};
    expectV3Rejected(dup, "env-missing");
    Json dupOrder = base; dupOrder["tables"]["environments"]["env-missing"] = {{"resources", {{{"kind", "dir"}, {"path", "/x"}}}}, {"createdAt", "x"}, {"updatedAt", "x"}};
    dupOrder["global"]["workspaceIds"] = {"w1", "w1"}; expectV3Rejected(dupOrder, "repeats workspace");
    Json dupEnv = dupOrder; dupEnv["global"]["workspaceIds"] = {"w1", "w2"};
    dupEnv["tables"]["workspaces"]["w2"] = {{"title", "u"}, {"defaultEnvironmentId", "env-missing"}, {"sessionIds", Json::array()}, {"createdAt", "x"}, {"updatedAt", "x"}};
    expectV3Rejected(dupEnv, "named by both");
    TempDir h; const auto storages = h.path / "storages"; const auto file = storages / "workspace.json";
    const std::string broken = "{\"unit\":{\"name\":\"workspace\",\"version\":3}"; writeText(file, broken);
    compat::WorkspaceStore store(storages); auto loaded = store.load(); CHECK(!loaded.ok()); CHECK(readText(file) == broken);
    agent::WorkspaceRegistry reg(h.path); CHECK(!reg.open().ok()); CHECK(readText(file) == broken);
  }

  // W-M5/W-M6：v2 备份后 save 失败（只读原文件）→原 v2 字节不动、完整备份在；解除后重试成功且 env 不重复。
  {
    TempDir h; const auto storages = h.path / "storages"; const auto file = storages / "workspace.json";
    const std::string oldPath = u8(h.path / "gone-retry");
    Json v2 = Json::object(); v2["unit"] = {{"name", "workspace"}, {"version", 2}};
    v2["global"] = {{"initialized", true}, {"defaultWorkspaceId", "ws-r"}, {"workspaceIds", {"ws-r"}}, {"archivedSessionIds", Json::array()}, {"pinnedSessionIds", Json::array()}};
    v2["tables"] = {{"workspaces", {{"ws-r", {{"path", oldPath}, {"title", "Retry"}, {"sessionIds", {"s1"}},
       {"createdAt", "2026-04-01T00:00:00.000Z"}, {"updatedAt", "2026-04-01T00:00:00.000Z"}}}}}};
    const std::string original = v2.dump(2) + "\n"; writeText(file, original);
    std::filesystem::permissions(file, std::filesystem::perms::owner_read, std::filesystem::perm_options::replace);
    compat::WorkspaceStore store(storages); compat::WorkspaceMigrationReport failed; auto bad = store.load(&failed);
    std::filesystem::permissions(file, std::filesystem::perms::owner_all, std::filesystem::perm_options::replace);
    CHECK(!bad.ok()); CHECK(!failed.migrated); CHECK(readText(file) == original);
    CHECK(Json::parse(readText(file))["unit"]["version"] == 2);
    CHECK(backupCount(h.path) == 1);
    std::filesystem::path backupFile;
    for (const auto& entry : std::filesystem::recursive_directory_iterator(h.path / "backups" / "wp25"))
      if (entry.is_regular_file()) backupFile = entry.path();
    CHECK(!backupFile.empty() && readText(backupFile) == original);
    compat::WorkspaceMigrationReport rep; auto good = store.load(&rep); CHECK(good.ok() && rep.migrated);
    CHECK(readText(file).find("\"version\": 3") != std::string::npos);
    CHECK(backupCount(h.path) >= 1 && readText(backupFile) == original);
    if (good.ok()) {
      CHECK(good.value().environments.size() == 1 && good.value().workspace_ids == std::vector<std::string>({"ws-r"}));
      CHECK(good.value().workspaces.at("ws-r").default_environment_id == good.value().environments.begin()->first);
      compat::WorkspaceMigrationReport third; auto again = store.load(&third); CHECK(again.ok() && !third.migrated && again.value().environments.size() == 1);
    }
  }

  // pendingMutation：按上游 recover 规则（pending id 不在 order；删 record、未引用 env、清标记）。
  {
    TempDir h; const auto storages = h.path / "storages"; const auto file = storages / "workspace.json";
    auto makePending = [&](const std::string& op, const std::string& wid, bool keepInOrder) {
      Json d = Json::object(); d["unit"] = {{"name", "workspace"}, {"version", 3}};
      d["global"] = {{"initialized", true}, {"workspaceIds", keepInOrder ? Json::array({"w-keep", wid}) : Json::array({"w-keep"})},
                     {"archivedSessionIds", Json::array()}, {"pinnedSessionIds", Json::array()}, {"pendingMutation", {{"operation", op}, {"workspaceId", wid}}}};
      d["tables"] = Json::object();
      d["tables"]["workspaces"] = {{"w-keep", {{"title", "keep"}, {"defaultEnvironmentId", "env-keep"}, {"sessionIds", {"s-keep"}},
          {"createdAt", "2026-05-01T00:00:00.000Z"}, {"updatedAt", "2026-05-01T00:00:00.000Z"}}},
        {wid, {{"title", "pending"}, {"defaultEnvironmentId", "env-pending"}, {"sessionIds", {"s-pending"}},
          {"createdAt", "2026-05-01T00:00:00.000Z"}, {"updatedAt", "2026-05-01T00:00:00.000Z"}}}};
      d["tables"]["environments"] = {{"env-keep", {{"resources", {{{"kind", "dir"}, {"path", "C:\\pending-keep"}}}}, {"createdAt", "x"}, {"updatedAt", "x"}}},
          {"env-pending", {{"resources", {{{"kind", "dir"}, {"path", "C:\\pending-gone"}}}}, {"createdAt", "x"}, {"updatedAt", "x"}}}};
      return d;
    };
    writeJson(file, makePending("create", "w-pending", false));
    compat::WorkspaceStore store(storages); auto rec = store.load(); CHECK(rec.ok());
    auto recovered = Json::parse(readText(file));
    CHECK(!recovered["global"].contains("pendingMutation"));
    CHECK(!recovered["tables"]["workspaces"].contains("w-pending"));
    CHECK(!recovered["tables"]["environments"].contains("env-pending"));
    CHECK(recovered["tables"]["workspaces"].contains("w-keep") && recovered["tables"]["environments"].contains("env-keep"));
    if (rec.ok()) { CHECK(rec.value().workspace_ids == std::vector<std::string>({"w-keep"})); CHECK(rec.value().environments.size() == 1); }
    const std::string after = readText(file); compat::WorkspaceStore store2(storages); CHECK(store2.load().ok()); CHECK(readText(file) == after);
    writeJson(file, makePending("delete", "w-pending", false)); auto rec2 = store2.load(); CHECK(rec2.ok());
    CHECK(Json::parse(readText(file))["tables"]["workspaces"].size() == 1);
    const std::string afterDelete = readText(file);
    writeJson(file, makePending("delete", "w-pending", true)); auto badPending = store2.load();
    CHECK(!badPending.ok() && badPending.error().message.find("still present") != std::string::npos);
    CHECK(readText(file) != afterDelete); // 写入了夹具本身，但加载失败不应再次改写
    const std::string preserve = readText(file); auto badAgain = store2.load(); CHECK(!badAgain.ok() && readText(file) == preserve);
  }


  // 最小 AppController 兼容：旧 UI 只用 path 的新 WorkspaceRecord 经 WorkspaceStore::save 仍落成合法 v3。
  {
    TempDir h; const auto storages = h.path / "storages"; const auto dir = h.path / "old-ui-dir";
    std::filesystem::create_directories(dir); const std::string dirPath = u8(dir);
    compat::WorkspaceSnapshot legacy; legacy.initialized = true;
    compat::WorkspaceRecord rec; rec.id = "ws-oldui"; rec.path = dirPath; rec.title = "Old UI";
    rec.created_at_ms = 1768000000000; rec.updated_at_ms = rec.created_at_ms;
    legacy.default_workspace_id = rec.id; legacy.workspace_ids = {rec.id}; legacy.workspaces[rec.id] = rec;
    compat::WorkspaceStore store(storages); CHECK(store.save(legacy).ok());
    auto parsed = Json::parse(readText(storages / "workspace.json"));
    CHECK(parsed["unit"]["version"] == 3);
    const auto& wr = parsed["tables"]["workspaces"]["ws-oldui"];
    CHECK(wr.contains("defaultEnvironmentId") && !wr.contains("path") && wr.size() == 5);
    const std::string envId = wr["defaultEnvironmentId"].get<std::string>();
    CHECK(parsed["tables"]["environments"].contains(envId));
    CHECK(parsed["tables"]["environments"][envId]["resources"][0]["path"] == dirPath);
    auto reloaded = store.load(); CHECK(reloaded.ok() && reloaded.value().workspaces.at("ws-oldui").path == dirPath);
    if (reloaded.ok()) {
      auto next = reloaded.value(); next.workspaces.at("ws-oldui").title = "Renamed by old UI";
      next.archived_session_ids.push_back("s-arch");
      CHECK(store.save(next).ok());
      auto after = store.load(); CHECK(after.ok() && after.value().workspaces.size() == 1 && after.value().environments.size() == 1);
      if (after.ok()) CHECK(after.value().workspaces.at("ws-oldui").title == "Renamed by old UI" && after.value().archived_session_ids == std::vector<std::string>({"s-arch"}));
    }
  }
  // Host Registry 核心：create（同目录可多组）/rename/attach/reorder/updateEnvironment/check/remove/订阅/失败不发布。
  {
    TempDir h; const auto dirMain = h.path / "main"; const auto dirExtra = h.path / "extra";
    std::filesystem::create_directories(dirMain); std::filesystem::create_directories(dirExtra);
    const std::string main = u8(dirMain), extra = u8(dirExtra);
    agent::WorkspaceRegistry reg(h.path); CHECK(reg.open().ok());
    int events = 0; uint64_t lastRev = 0;
    auto sub = reg.subscribe([&](const agent::DomainChange& c) { ++events; lastRev = c.revision; });
    auto first = reg.create(main); CHECK(first.ok());
    CHECK(first.ok() && first.value().title == "main" && first.value().default_environment_id.rfind("env-", 0) == 0);
    std::string id1; if (first.ok()) id1 = first.value().id;
    CHECK(reg.snapshot()->revision == 1 && events == 1 && lastRev == 1);
    // rc.1：普通 create 不写 defaultWorkspaceId，该身份只由 initializeDefault 首次使用建立。
    CHECK(!reg.snapshot()->default_workspace_id.has_value());
    if (!first.ok()) return;
    auto env1 = reg.environment(first.value().default_environment_id); CHECK(env1.has_value() && env1->resources.size() == 1 && env1->resources[0].path == main);
    // rc.1：同一主目录再次 create 复用既有工作区，标题与 revision 均不变。
    auto reused = reg.create(main, "Second"); CHECK(reused.ok() && reused.value().id == id1 && reused.value().title == "main");
    CHECK(reg.snapshot()->workspaces.size() == 1 && reg.snapshot()->revision == 1 && events == 1);
    auto sameMain = reg.findByMainDirectory(main);
    CHECK(sameMain.size() == 1 && sameMain[0].id == id1);
    CHECK(reg.findByMainDirectory(u8(h.path / "no-such-dir")).empty());
    auto second = reg.create(extra, "Second"); CHECK(second.ok());
    CHECK(second.ok() && second.value().title == "Second" && second.value().id != id1);
    std::string id2; if (second.ok()) id2 = second.value().id;
    CHECK(reg.snapshot()->workspaces.size() == 2 && reg.snapshot()->ordered_workspace_ids == std::vector<std::string>({id2, id1}));
    CHECK(!reg.snapshot()->default_workspace_id.has_value() && events == 2);
    CHECK(reg.resolveByPath(main).has_value() && reg.resolveByPath(main)->id == id1);
    CHECK(reg.resolveByPath(extra).has_value() && reg.resolveByPath(extra)->id == id2);
    CHECK(reg.rename(id2, "Second").ok() && reg.snapshot()->revision == 3 && events == 3);
    CHECK(reg.rename(id2, "Second").ok() && reg.snapshot()->revision == 4); // 允许同名
    CHECK(reg.rename("missing", "x").error().code == "workspace-not-found");
    CHECK(reg.attachSession(id1, "s1").ok()); CHECK(reg.attachSession(id1, "s2", "s1").ok());
    auto ws1 = reg.snapshot()->workspaces.at(id1); CHECK(ws1.session_ids == std::vector<std::string>({"s2", "s1"}));
    const uint64_t revAfterAttach = reg.snapshot()->revision; const int eventsAfterAttach = events;
    CHECK(reg.attachSession(id1, "s1").ok() && reg.snapshot()->revision == revAfterAttach && events == eventsAfterAttach);
    auto owned = reg.attachSession(id2, "s1"); CHECK(!owned.ok() && owned.error().code == "session-owned" && reg.snapshot()->revision == revAfterAttach);
    CHECK(reg.resolveBySession("s1").has_value() && reg.resolveBySession("s1")->id == id1);
    CHECK(reg.resolveBySession("unknown") == std::nullopt);
    auto order = reg.reorder(id2, id1); CHECK(order.ok());
    CHECK(reg.snapshot()->ordered_workspace_ids == std::vector<std::string>({id2, id1})); // 已在锚点前：幂等不改序
    CHECK(reg.reorder(id1, std::nullopt).ok()); CHECK(reg.snapshot()->ordered_workspace_ids.back() == id1);
    auto badOrder = reg.reorder(id1, "missing"); CHECK(!badOrder.ok() && badOrder.error().code == "workspace-not-found");
    auto updated = reg.updateEnvironment(first.value().default_environment_id, {{"dir", main}, {"dir", extra}});
    CHECK(updated.ok() && updated.value().resources.size() == 2 && updated.value().resources[1].path == extra);
    CHECK(reg.updateEnvironment(first.value().default_environment_id, {}).error().code == "environment-resources-invalid");
    CHECK(reg.updateEnvironment("missing-env", {{"dir", main}}).error().code == "environment-not-found");
    CHECK(reg.updateEnvironment(first.value().default_environment_id, {{"dir", u8(h.path / "nope")}}).error().code == "environment-resources-invalid");
    CHECK(reg.updateEnvironment(first.value().default_environment_id, {{"dir", "relative-dir"}}).error().code == "environment-resources-invalid");
    auto sshCheck = reg.checkResources({{"dir", "ssh://host/abs"}}); CHECK(sshCheck.ok() && sshCheck.value().unavailable.empty() && !sshCheck.value().items[0].local);
    auto missingCheck = reg.checkResources({{"dir", main}, {"dir", u8(h.path / "nope")}}); CHECK(missingCheck.ok() && missingCheck.value().unavailable.size() == 1);
    // 保存失败不改变内存快照/revision，恢复权限后可重试成功。
    const auto file = h.path / "storages" / "workspace.json"; const std::string before = readText(file); const uint64_t revBeforeFail = reg.snapshot()->revision;
    std::filesystem::permissions(file, std::filesystem::perms::owner_read, std::filesystem::perm_options::replace);
    auto failRename = reg.rename(id2, "should-not-commit");
    std::filesystem::permissions(file, std::filesystem::perms::owner_all, std::filesystem::perm_options::replace);
    CHECK(!failRename.ok()); CHECK(readText(file) == before); CHECK(reg.snapshot()->revision == revBeforeFail && reg.snapshot()->workspaces.at(id2).title == "Second");
    CHECK(reg.rename(id2, "now-commits").ok() && reg.snapshot()->workspaces.at(id2).title == "now-commits");
    const std::string env2 = reg.snapshot()->workspaces.at(id2).default_environment_id;
    CHECK(reg.remove(id2).ok()); CHECK(!reg.snapshot()->workspaces.contains(id2) && !reg.snapshot()->environments.contains(env2));
    CHECK(reg.remove("missing").error().code == "workspace-not-found");
    const std::string env1Id = reg.snapshot()->workspaces.at(id1).default_environment_id;
    CHECK(reg.remove(id1).ok()); CHECK(reg.snapshot()->ordered_workspace_ids.empty() && reg.snapshot()->environments.empty());
    CHECK(!reg.snapshot()->default_workspace_id.has_value());
    sub.reset();
    TempDir h2; auto sshReg = agent::WorkspaceRegistry(h2.path); CHECK(sshReg.open().ok());
    auto sshWs = sshReg.create("ssh://host/abs"); CHECK(sshWs.ok());
    if (sshWs.ok()) {
      auto rejected = sshReg.updateEnvironment(sshWs.value().default_environment_id, {{"dir", main}});
      CHECK(!rejected.ok() && rejected.error().code == "environment-resources-invalid");
      CHECK(sshReg.snapshot()->environments.at(sshWs.value().default_environment_id).resources[0].path == "ssh://host/abs");
    }
  }
  // 已删除会话的 sessionId 不进入快照（membership 仍按 durable 记录解析），下一次写入裁剪落盘。
  {
    TempDir h; const auto dir = h.path / "main"; std::filesystem::create_directories(dir);
    const std::string main = u8(dir);
    compat::SessionHeader live_hdr;
    live_hdr.id = "s-live";
    live_hdr.created_at_ms = 1790000000000LL;
    live_hdr.cwd = main;
    compat::SessionStore live_store(h.path / "sessions");
    auto live_handle = live_store.createSession(live_hdr); CHECK(live_handle.ok());
    if (live_handle) live_handle.value().close();
    Json v3 = Json::object(); v3["unit"] = {{"name", "workspace"}, {"version", 3}};
    v3["global"] = {{"initialized", true}, {"workspaceIds", {"w1"}}};
    v3["tables"] = Json::object();
    v3["tables"]["workspaces"] = {{"w1", {{"title", "one"}, {"defaultEnvironmentId", "env-one"},
      {"sessionIds", {"s-deleted", "s-live"}}, {"createdAt", "2026-03-01T00:00:00.000Z"}, {"updatedAt", "2026-03-01T00:00:00.000Z"}}}};
    v3["tables"]["environments"] = {{"env-one", {{"resources", {{{"kind", "dir"}, {"path", main}}}},
      {"createdAt", "2026-03-01T00:00:00.000Z"}, {"updatedAt", "2026-03-01T00:00:00.000Z"}}}};
    writeJson(h.path / "storages" / "workspace.json", v3);
    agent::WorkspaceRegistry reg(h.path); CHECK(reg.open().ok());
    CHECK(reg.snapshot()->workspaces.at("w1").session_ids == std::vector<std::string>({"s-live"}));
    CHECK(reg.resolveBySession("s-deleted").has_value() && reg.resolveBySession("s-deleted")->id == "w1");
    CHECK(reg.resolveBySession("s-live").has_value() && reg.resolveBySession("s-live")->id == "w1");
    CHECK(reg.rename("w1", "renamed").ok());
    auto persisted = Json::parse(readText(h.path / "storages" / "workspace.json"));
    CHECK(persisted["tables"]["workspaces"]["w1"]["sessionIds"] == Json::array({"s-live"}));
  }

  // RC.1 首启：initialized=false 或空 home 时按 canonical cwd 补齐历史工作区并原子置 initialized=true。
  {
    TempDir h;
    const auto dir_a = h.path / "proj-a";
    const auto dir_b = h.path / "proj-b";
    std::filesystem::create_directories(dir_a);
    std::filesystem::create_directories(dir_b);
    compat::SessionStore store(h.path / "sessions");
    auto add_session = [&](const std::string& id, std::optional<std::filesystem::path> cwd, int64_t created) {
      compat::SessionHeader hdr;
      hdr.id = id;
      hdr.created_at_ms = created;
      if (cwd.has_value()) hdr.cwd = u8(*cwd);
      auto wh = store.createSession(hdr);
      CHECK(wh.ok());
      if (wh) wh.value().close();
    };
    add_session("s-a-old", dir_a, 1000);
    add_session("s-a-new", dir_a, 3000);
    add_session("s-b", dir_b, 2000);
    add_session("s-bad", dir_a / "missing-dir", 4000);
    add_session("s-nocwd", std::nullopt, 5000);
    agent::WorkspaceRegistry reg(h.path);
    CHECK(reg.open().ok());
    auto snap = reg.snapshot();
    CHECK(snap->initialized && snap->ordered_workspace_ids.size() == 2 && snap->workspaces.size() == 2 &&
          snap->environments.size() == 2);
    if (snap->ordered_workspace_ids.size() == 2) {
      const auto& first = snap->workspaces.at(snap->ordered_workspace_ids[0]);
      const auto& second = snap->workspaces.at(snap->ordered_workspace_ids[1]);
      CHECK(snap->environments.at(first.default_environment_id).resources.front().path ==
            u8(std::filesystem::canonical(dir_a)));
      CHECK(snap->environments.at(second.default_environment_id).resources.front().path ==
            u8(std::filesystem::canonical(dir_b)));
      CHECK(first.title == "proj-a" && second.title == "proj-b");
      CHECK(first.session_ids == std::vector<std::string>({"s-a-new", "s-a-old"}));
      CHECK(second.session_ids == std::vector<std::string>({"s-b"}));
      CHECK(first.created_at_iso == compat::formatIso8601Utc(3000) &&
            second.created_at_iso == compat::formatIso8601Utc(2000));
      CHECK(snap->environments.at(first.default_environment_id).created_at_iso == compat::formatIso8601Utc(3000));
    }
    const auto file = h.path / "storages" / "workspace.json";
    const std::string persisted = readText(file);
    auto persisted_json = Json::parse(persisted);
    CHECK(persisted_json["global"]["initialized"] == true && persisted_json["global"]["workspaceIds"].size() == 2);
    CHECK(persisted_json["tables"]["workspaces"].size() == 2 && persisted_json["tables"]["environments"].size() == 2);
    const auto mtime = std::filesystem::last_write_time(file);
    agent::WorkspaceRegistry reopened(h.path);
    CHECK(reopened.open().ok());
    CHECK(readText(file) == persisted && std::filesystem::last_write_time(file) == mtime);
    CHECK(reopened.snapshot()->initialized && reopened.snapshot()->ordered_workspace_ids == snap->ordered_workspace_ids);
  }

  // 已有 initialized=false 记录时：历史 sessionIds 前插、保留原 createdAt/标题，新目录建 ws，最后重排并置 true。
  {
    TempDir h;
    const auto dir_a = h.path / "existing-a";
    const auto dir_b = h.path / "new-b";
    std::filesystem::create_directories(dir_a);
    std::filesystem::create_directories(dir_b);
    compat::SessionStore store(h.path / "sessions");
    auto add_session = [&](const std::string& id, std::optional<std::filesystem::path> cwd, int64_t created) {
      compat::SessionHeader hdr;
      hdr.id = id;
      hdr.created_at_ms = created;
      if (cwd.has_value()) hdr.cwd = u8(*cwd);
      auto wh = store.createSession(hdr);
      CHECK(wh.ok());
      if (wh) wh.value().close();
    };
    add_session("s-new", dir_a, 5000);
    add_session("s-old", dir_a, 1000);
    add_session("s-stored", std::nullopt, 500);
    add_session("s-b", dir_b, 2000);
    const std::string old_created = "2026-01-01T00:00:00.000Z";
    const std::string main_a = u8(std::filesystem::canonical(dir_a));
    Json doc = Json::object();
    doc["unit"] = {{"name", "workspace"}, {"version", 3}};
    doc["global"] = {{"initialized", false}, {"workspaceIds", {"w-a"}}};
    doc["tables"] = Json::object();
    doc["tables"]["workspaces"] = {{"w-a", {{"title", "keeping"}, {"defaultEnvironmentId", "env-a"},
      {"sessionIds", {"s-old", "s-stored"}}, {"createdAt", old_created}, {"updatedAt", old_created}}}};
    doc["tables"]["environments"] = {{"env-a", {{"resources", {{{"kind", "dir"}, {"path", main_a}}}},
      {"createdAt", old_created}, {"updatedAt", old_created}}}};
    writeJson(h.path / "storages" / "workspace.json", doc);
    agent::WorkspaceRegistry reg(h.path);
    CHECK(reg.open().ok());
    auto snap = reg.snapshot();
    CHECK(snap->initialized && snap->workspaces.size() == 2 && snap->ordered_workspace_ids.size() == 2);
    CHECK(snap->ordered_workspace_ids[0] == "w-a");
    const auto& ws_a = snap->workspaces.at("w-a");
    CHECK(ws_a.title == "keeping" && ws_a.created_at_iso == old_created);
    CHECK(ws_a.updated_at_iso != old_created && ws_a.session_ids == std::vector<std::string>({"s-new", "s-old", "s-stored"}));
    if (snap->ordered_workspace_ids.size() == 2) {
      const auto& ws_b = snap->workspaces.at(snap->ordered_workspace_ids[1]);
      CHECK(ws_b.title == "new-b" && ws_b.session_ids == std::vector<std::string>({"s-b"}));
      CHECK(ws_b.created_at_iso == compat::formatIso8601Utc(2000));
    }
  }

  // bootstrap 落盘失败时 open 必须失败且原文件字节不变；解除只读后重试成功。
  {
    TempDir h;
    const auto file = h.path / "storages" / "workspace.json";
    Json doc = Json::object();
    doc["unit"] = {{"name", "workspace"}, {"version", 3}};
    doc["global"] = {{"initialized", false}, {"workspaceIds", Json::array()}};
    doc["tables"] = {{"workspaces", Json::object()}, {"environments", Json::object()}};
    writeJson(file, doc);
    const std::string raw = readText(file);
    std::filesystem::permissions(file, std::filesystem::perms::owner_read, std::filesystem::perm_options::replace);
    agent::WorkspaceRegistry failed(h.path);
    CHECK(!failed.open().ok() && !failed.isOpen());
    std::filesystem::permissions(file, std::filesystem::perms::owner_all, std::filesystem::perm_options::replace);
    CHECK(readText(file) == raw && Json::parse(readText(file))["global"]["initialized"] == false);
    agent::WorkspaceRegistry retried(h.path);
    CHECK(retried.open().ok() && retried.snapshot()->initialized);
    CHECK(readText(file) != raw);
  }

  // 上游 initializeDefault：首次使用建默认工作区并写 defaultWorkspaceId；普通 create 不覆盖该身份。
  {
    TempDir h;
    const auto target = h.path / "nested" / "Workspace";
    agent::WorkspaceRegistry reg(h.path);
    CHECK(reg.open().ok());
    auto first = reg.initializeDefault(u8(target));
    CHECK(first.ok() && first.value().has_value());
    if (first.ok() && first.value().has_value()) {
      const auto ws = first.value().value();
      CHECK(ws.title == "Workspace" && std::filesystem::is_directory(target));
      CHECK(ws.session_ids.empty() && reg.snapshot()->default_workspace_id.has_value() &&
            *reg.snapshot()->default_workspace_id == ws.id);
      CHECK(reg.snapshot()->initialized && reg.snapshot()->ordered_workspace_ids == std::vector<std::string>({ws.id}));
      auto env = reg.environment(ws.default_environment_id);
      CHECK(env.has_value() && env->resources.size() == 1 &&
            env->resources[0].path == u8(std::filesystem::canonical(target)));
      auto persisted = Json::parse(readText(h.path / "storages" / "workspace.json"));
      CHECK(persisted["global"]["defaultWorkspaceId"] == ws.id && persisted["global"]["initialized"] == true);
      const auto other = h.path / "other";
      std::filesystem::create_directories(other);
      auto extra = reg.create(u8(other));
      CHECK(extra.ok());
      CHECK(reg.snapshot()->default_workspace_id.has_value() && *reg.snapshot()->default_workspace_id == ws.id);
      CHECK(reg.snapshot()->ordered_workspace_ids.size() == 2 && reg.snapshot()->ordered_workspace_ids[1] == ws.id);
      const auto unused = h.path / "unused";
      auto again = reg.initializeDefault(u8(unused));
      CHECK(again.ok() && again.value().has_value() && again.value()->id == ws.id);
      CHECK(!std::filesystem::exists(unused));
      CHECK(reg.remove(ws.id).ok());
      const auto unused2 = h.path / "unused2";
      auto after_delete = reg.initializeDefault(u8(unused2));
      CHECK(after_delete.ok() && !after_delete.value().has_value());
      CHECK(!std::filesystem::exists(unused2));
      CHECK(reg.snapshot()->default_workspace_id.has_value() && *reg.snapshot()->default_workspace_id == ws.id);
    }
  }

  // initializeDefault 的不可用条件：持久化历史、已归档 session、已有工作区、目录占位为文件。
  {
    TempDir h;
    const auto dir = h.path / "proj";
    std::filesystem::create_directories(dir);
    compat::SessionStore store(h.path / "sessions");
    compat::SessionHeader hdr;
    hdr.id = "s-history";
    hdr.cwd = u8(dir);
    hdr.created_at_ms = 1000;
    auto wh = store.createSession(hdr);
    CHECK(wh.ok());
    if (wh) wh.value().close();
    Json doc = Json::object();
    doc["unit"] = {{"name", "workspace"}, {"version", 3}};
    doc["global"] = {{"initialized", true}, {"workspaceIds", Json::array()}};
    doc["tables"] = {{"workspaces", Json::object()}, {"environments", Json::object()}};
    writeJson(h.path / "storages" / "workspace.json", doc);
    agent::WorkspaceRegistry reg(h.path);
    CHECK(reg.open().ok());
    const auto target = h.path / "must-not-create";
    auto blocked = reg.initializeDefault(u8(target));
    CHECK(blocked.ok() && !blocked.value().has_value());
    CHECK(!std::filesystem::exists(target) && reg.snapshot()->ordered_workspace_ids.empty());
  }
  {
    TempDir h;
    agent::WorkspaceRegistry reg(h.path);
    CHECK(reg.open().ok());
    CHECK(reg.setSessionsArchived({"s-archived"}, true).ok());
    const auto target = h.path / "archived-block";
    auto blocked = reg.initializeDefault(u8(target));
    CHECK(blocked.ok() && !blocked.value().has_value());
    CHECK(!std::filesystem::exists(target));
  }
  {
    TempDir h;
    const auto dir = h.path / "existing";
    std::filesystem::create_directories(dir);
    agent::WorkspaceRegistry reg(h.path);
    CHECK(reg.open().ok());
    CHECK(reg.create(u8(dir)).ok());
    const auto target = h.path / "existing-block";
    auto blocked = reg.initializeDefault(u8(target));
    CHECK(blocked.ok() && !blocked.value().has_value());
    CHECK(!std::filesystem::exists(target));
  }
  {
    TempDir h;
    agent::WorkspaceRegistry reg(h.path);
    CHECK(reg.open().ok());
    const auto occupied = h.path / "occupied";
    writeText(occupied, "occupied");
    auto failed = reg.initializeDefault(u8(occupied));
    CHECK(!failed.ok() && !reg.snapshot()->default_workspace_id.has_value());
    CHECK(reg.snapshot()->ordered_workspace_ids.empty());
    std::filesystem::remove(occupied);
    auto retried = reg.initializeDefault(u8(occupied));
    CHECK(retried.ok() && retried.value().has_value());
  }
  // W7a：Windows 安装版拒绝把安装目录（含其后代与经 .. 折回的路径）作为工作区或新增环境资源，确认后放行。
  {
    CHECK(!agent::insideInstallationDirectory("D:\\other\\dir", "C:\\Program Files\\DeepSeek Harness"));
    CHECK(agent::insideInstallationDirectory(
        "c:\\program files\\deepseek harness\\resources\\app", "C:\\Program Files\\DeepSeek Harness"));
    CHECK(!agent::insideInstallationDirectory(
        "C:\\Program Files\\DeepSeek Harness_backup\\app", "C:\\Program Files\\DeepSeek Harness"));
    // 扩展/设备前缀写法与规范路径按同一 Windows 路径规则比较
    CHECK(agent::insideInstallationDirectory(
        "\\\\?\\C:\\Program Files\\DeepSeek Harness\\resources", "C:\\Program Files\\DeepSeek Harness"));
    CHECK(agent::insideInstallationDirectory(
        "\\\\.\\C:\\Program Files\\DeepSeek Harness\\resources", "C:\\Program Files\\DeepSeek Harness"));
    CHECK(agent::insideInstallationDirectory(
        "\\\\?\\UNC\\server\\share\\app", "\\\\server\\share"));
    // 安装目录配置必须是 Windows 完全限定路径；空串表示未启用守卫
    CHECK(agent::isValidInstallationDirectory(""));
    CHECK(agent::isValidInstallationDirectory("C:\\Program Files\\DeepSeek Harness"));
    CHECK(agent::isValidInstallationDirectory("D:/Apps/DeepSeek Harness/"));
    CHECK(agent::isValidInstallationDirectory("\\\\server\\share\\DeepSeek Harness"));
    CHECK(!agent::isValidInstallationDirectory("relative\\dir"));
    CHECK(!agent::isValidInstallationDirectory("\\rooted"));
    CHECK(!agent::isValidInstallationDirectory("/opt/dsh"));
    CHECK(!agent::isValidInstallationDirectory("C:relative"));
    CHECK(!agent::isValidInstallationDirectory("\\\\?\\C:\\Program Files\\DeepSeek Harness"));
    CHECK(!agent::isValidInstallationDirectory("\\\\.\\C:\\Program Files\\DeepSeek Harness"));
    CHECK(!agent::isValidInstallationDirectory("\\\\?\\UNC\\server\\share"));
    CHECK(!agent::isValidInstallationDirectory("\\\\server"));
#ifdef _WIN32
    TempDir h;
    const auto install = h.path / "install";
    const auto nested = install / "resources";
    const auto nested2 = install / "other";
    const auto outside = h.path / "outside";
    std::filesystem::create_directories(nested);
    std::filesystem::create_directories(nested2);
    std::filesystem::create_directories(outside);
    agent::WorkspaceRegistry reg(h.path, {}, u8(install));
    CHECK(reg.open().ok());
    auto denied = reg.create(u8(nested));
    CHECK(!denied.ok() && denied.error().code == "workspace/installation-directory");
    CHECK(denied.error().message.find(u8(nested)) != std::string::npos);
    CHECK(denied.error().path.has_value() && *denied.error().path == u8(nested));
    CHECK(reg.snapshot()->ordered_workspace_ids.empty());
    auto traversal = reg.create(u8(outside) + "\\..\\install\\resources");
    CHECK(!traversal.ok() && traversal.error().code == "workspace/installation-directory");
    CHECK(traversal.error().path.has_value() && *traversal.error().path == u8(nested));
    auto accepted = reg.create(u8(nested), std::nullopt, true);
    CHECK(accepted.ok());
    CHECK(accepted.ok() && reg.create(u8(nested)).ok());  // 已存在的工作区不受守卫影响
    auto check = reg.checkResources({{agent::DirectoryResource{"dir", u8(nested)}}});
    CHECK(check.ok() && check.value().inside_installation_directory.size() == 1);
    // \\?\ 长路径别名与符号链接别名：checkResources 按规范路径判定，与 create 的拒绝入口一致
    const std::string long_nested = utf::wideToUtf8(L"\\\\?\\" + nested.wstring());
    auto long_check = reg.checkResources({{agent::DirectoryResource{"dir", long_nested}}});
    CHECK(long_check.ok() && long_check.value().inside_installation_directory.size() == 1);
    CHECK(long_check.ok() && long_check.value().inside_installation_directory[0] == long_nested);
    CHECK(long_check.ok() && long_check.value().items.size() == 1 && long_check.value().items[0].path == long_nested);
    auto long_create = reg.create(long_nested);
    CHECK(long_create.ok() && accepted.ok() && long_create.value().id == accepted.value().id);
    std::error_code link_ec;
    const auto alias = h.path / "install-alias";
    std::filesystem::create_directory_symlink(install, alias, link_ec);
    if (!link_ec) {
      auto alias_check = reg.checkResources({{agent::DirectoryResource{"dir", u8(alias)}}});
      CHECK(alias_check.ok() && alias_check.value().inside_installation_directory.size() == 1);
      auto alias_denied = reg.create(u8(alias));
      CHECK(!alias_denied.ok() && alias_denied.error().code == "workspace/installation-directory");
      CHECK(alias_denied.error().path.has_value() && *alias_denied.error().path == u8(install));
    }
    auto outside_ws = reg.create(u8(outside));
    CHECK(outside_ws.ok());
    if (accepted.ok()) {
      const auto env_id = accepted.value().default_environment_id;
      std::vector<agent::DirectoryResource> resources{{agent::DirectoryResource{"dir", u8(nested)}}} ;
      resources.push_back(agent::DirectoryResource{"dir", u8(nested2)});
      auto add_denied = reg.updateEnvironment(env_id, resources);
      CHECK(!add_denied.ok() && add_denied.error().code == "workspace/installation-directory");
      CHECK(add_denied.error().path.has_value() && *add_denied.error().path == u8(nested2));
      auto add_ok = reg.updateEnvironment(env_id, resources, true);
      CHECK(add_ok.ok() && add_ok.value().resources.size() == 2);
    }
    // 非法安装目录配置：构造与 setter 都拒绝，新增本地目录 fail-closed；空值恢复为不启用守卫
    agent::WorkspaceRegistry invalid_reg(h.path, {}, std::string("relative\\install"));
    CHECK(!invalid_reg.open().ok());
    auto bad_set = reg.setInstallationDirectory("\\\\?\\C:\\Program Files\\DeepSeek Harness");
    CHECK(!bad_set.ok() && bad_set.error().code == "workspace/installation-directory-config-invalid");
    CHECK(!bad_set.error().path.has_value());
    const auto after_invalid = h.path / "after-invalid";
    std::filesystem::create_directories(after_invalid);
    auto closed = reg.create(u8(after_invalid));
    CHECK(!closed.ok() && closed.error().code == "workspace/installation-directory-config-invalid");
    CHECK(!closed.error().path.has_value());
    auto closed_check = reg.checkResources({{agent::DirectoryResource{"dir", u8(after_invalid)}}});
    CHECK(!closed_check.ok());
    CHECK(reg.setInstallationDirectory("").ok());
#endif
  }
}


void testWorkspaceRegistryOwnershipAndSessionFlags() {
  using namespace dsh;
  TempDir h; const auto dir = h.path / "same-dir"; const auto other_dir = h.path / "other-dir";
  std::filesystem::create_directories(dir); std::filesystem::create_directories(other_dir);
  auto u8 = [](const std::filesystem::path& p) { return dsh::utf::wideToUtf8(p.wstring()); };
  const std::string path = u8(dir);
  const std::string other_path = u8(other_dir);
  agent::WorkspaceRegistry reg(h.path); CHECK(reg.open().ok());
  int events = 0; auto sub = reg.subscribe([&](const agent::DomainChange&) { ++events; });
  auto a = reg.create(path, "A");
  auto reused = reg.create(path, "B");
  CHECK(reused.ok() && a.ok() && reused.value().id == a.value().id && reused.value().title == "A");
  auto b = reg.create(other_path, "B");
  CHECK(a.ok() && b.ok() && a.value().id != b.value().id);
  if (!a.ok() || !b.ok()) return;
  const std::string aId = a.value().id, bId = b.value().id, aEnv = a.value().default_environment_id, bEnv = b.value().default_environment_id;
  CHECK(aEnv != bEnv && reg.snapshot()->environments.size() == 2);
  auto snap = reg.compatSnapshot(); CHECK(snap.workspaces.size() == 2 && snap.environments.size() == 2 && snap.workspaces.at(aId).path == path && snap.workspaces.at(bId).path == other_path);
  CHECK(reg.attachSession(aId, "s-shared", "anchor").ok());
  CHECK(reg.snapshot()->workspaces.at(aId).session_ids == std::vector<std::string>({"s-shared"}));
  const uint64_t rev = reg.snapshot()->revision; const int ev = events;
  auto denied = reg.attachSession(bId, "s-shared"); CHECK(!denied.ok() && denied.error().code == "session-owned" && reg.snapshot()->revision == rev && events == ev && reg.snapshot()->workspaces.at(bId).session_ids.empty());
  CHECK(reg.attachSession(aId, "s-shared").ok() && reg.snapshot()->revision == rev && events == ev); // 同 ws 幂等
  CHECK(reg.resolveBySession("s-shared")->id == aId && reg.resolveBySession("s-unknown") == std::nullopt);
  CHECK(reg.detachSession("", "s-shared").ok() && reg.snapshot()->revision == rev + 1 && reg.snapshot()->workspaces.at(aId).session_ids.empty());
  CHECK(reg.attachSession(bId, "s-shared").ok() && reg.resolveBySession("s-shared")->id == bId);
  CHECK(reg.setSessionsArchived({"s-shared"}, true).ok());
  CHECK(reg.snapshot()->archived_session_ids == std::vector<std::string>({"s-shared"}));
  const uint64_t archivedRev = reg.snapshot()->revision; const int archivedEv = events;
  auto archivedPin = reg.setSessionPinned("s-shared", true);
  CHECK(!archivedPin.ok() && archivedPin.error().code == "WorkspaceArchivedSessionPinError");
  CHECK(archivedPin.error().message.find("archived") != std::string::npos);
  CHECK(reg.snapshot()->revision == archivedRev && events == archivedEv);
  CHECK(reg.snapshot()->archived_session_ids == std::vector<std::string>({"s-shared"}) && reg.snapshot()->pinned_session_ids.empty()); // archived 不自动解档
  CHECK(reg.setSessionsArchived({"s-shared"}, false).ok() && reg.snapshot()->archived_session_ids.empty());
  CHECK(reg.setSessionPinned("s-shared", true).ok());
  CHECK(reg.snapshot()->pinned_session_ids == std::vector<std::string>({"s-shared"}));
  const uint64_t pinnedRev = reg.snapshot()->revision; const int pinnedEv = events;
  CHECK(reg.setSessionPinned("s-shared", true).ok() && reg.snapshot()->revision == pinnedRev && events == pinnedEv); // 已 pinned 再 pin no-op
  CHECK(reg.setSessionPinned("s-newer", true).ok());
  CHECK(reg.snapshot()->pinned_session_ids == std::vector<std::string>({"s-newer", "s-shared"})); // 最新 pin 前插
  const uint64_t orderRev = reg.snapshot()->revision; const int orderEv = events;
  CHECK(reg.setSessionPinned("s-newer", true).ok() && reg.snapshot()->pinned_session_ids == std::vector<std::string>({"s-newer", "s-shared"}) && reg.snapshot()->revision == orderRev && events == orderEv);
  CHECK(reg.setSessionPinned("s-shared", false).ok() && reg.snapshot()->pinned_session_ids == std::vector<std::string>({"s-newer"}));
  const uint64_t unpinRev = reg.snapshot()->revision; const int unpinEv = events;
  CHECK(reg.setSessionPinned("s-shared", false).ok() && reg.snapshot()->revision == unpinRev && events == unpinEv);
  CHECK(reg.setSessionsArchived({"s-newer"}, true).ok());
  CHECK(reg.snapshot()->archived_session_ids == std::vector<std::string>({"s-newer"}) && reg.snapshot()->pinned_session_ids.empty()); // archive 清除 pin 互斥
  CHECK(reg.setSessionsArchived({"s-newer"}, false).ok() && reg.snapshot()->archived_session_ids.empty());
  const uint64_t stableRev = reg.snapshot()->revision; const int stableEv = events;
  CHECK(reg.setSessionsArchived({"never-seen"}, false).ok() && reg.snapshot()->revision == stableRev && events == stableEv);
  CHECK(reg.setSessionPinned("never-seen", false).ok() && reg.snapshot()->revision == stableRev && events == stableEv);
  CHECK(reg.rename(bId, "B renamed").ok());
  CHECK(reg.remove(bId).ok());
  CHECK(reg.snapshot()->workspaces.contains(aId) && reg.snapshot()->environments.contains(aEnv));
  CHECK(!reg.snapshot()->workspaces.contains(bId) && !reg.snapshot()->environments.contains(bEnv));
  CHECK(!reg.snapshot()->default_workspace_id.has_value());
  // 删除同目录另一组不误删第一组及其环境；重新打开仍是同一持久化状态。
  agent::WorkspaceRegistry reopened(h.path); CHECK(reopened.open().ok());
  CHECK(reopened.snapshot()->workspaces.size() == 1 && reopened.snapshot()->workspaces.at(aId).title == "A");
  CHECK(reopened.snapshot()->environments.size() == 1 && reopened.snapshot()->environments.contains(aEnv));
  CHECK(!reopened.resolveBySession("s-shared").has_value()); // 删除工作区后归属解除，不残留悬空归属
  // 两个工作区可以通过稳定 id 分别 rename，互不影响。
  CHECK(reg.rename(aId, "A renamed").ok() && reg.snapshot()->workspaces.at(aId).title == "A renamed");
  sub.reset();
}
void testWorkspaceSessionDeletion() {
  using namespace dsh;
  TempDir h;
  const auto dir = h.path / "proj";
  std::filesystem::create_directories(dir);
  const std::string cwd = utf::wideToUtf8(dir.wstring());
  auto store = std::make_shared<compat::SessionStore>(h.path / "sessions");
  auto bus = std::make_shared<EventBus>();
  auto mgr = std::make_shared<agent::SessionManager>(store, nullptr, nullptr, nullptr, bus, 4);
  auto reg = std::make_shared<agent::WorkspaceRegistry>(h.path);
  CHECK(reg->open().ok());
  reg->bindSessionRuntime(store, mgr, bus);
  auto ws = reg->create(cwd, "W");
  CHECK(ws.ok());
  if (!ws.ok()) return;
  const std::string ws_id = ws.value().id;
  auto make_session = [&](const std::string& id, std::optional<std::string> origin,
                          std::optional<std::string> parent) {
    compat::SessionHeader hdr;
    hdr.id = id;
    hdr.cwd = cwd;
    hdr.created_at_ms = 1730000000000LL;
    hdr.is_seeded = false;
    hdr.origin = std::move(origin);
    hdr.parent_session = std::move(parent);
    auto wh = store->createSession(hdr);
    CHECK(wh.ok());
    if (wh) wh.value().close();
  };
  make_session("root", std::nullopt, std::nullopt);
  make_session("child-sub", std::string("subagent"), std::string("root"));
  make_session("grand-side", std::string("side"), std::string("child-sub"));
  make_session("side-child", std::string("side"), std::string("root"));
  make_session("fork-child", std::nullopt, std::string("root"));
  make_session("rewind-child", std::string("rewind"), std::string("root"));
  make_session("other", std::nullopt, std::nullopt);
  make_session("creator", std::nullopt, std::nullopt);
  make_session("sub-of-creator", std::string("subagent"), std::string("creator"));
  CHECK(reg->attachSession(ws_id, "root").ok());
  CHECK(reg->attachSession(ws_id, "fork-child").ok());
  CHECK(reg->attachSession(ws_id, "other").ok());
  CHECK(reg->setSessionPinned("root", true).ok());
  CHECK(reg->setSessionPinned("other", true).ok());
  CHECK(reg->setSessionsArchived({"child-sub"}, true).ok());
  // 预热 SessionManager 元数据缓存，验证 deleted 通知会彻底移除。
  CHECK(mgr->findKnownHeader("child-sub").has_value());
  std::vector<std::string> stop_ids;
  std::vector<std::string> deleted_ids;
  std::vector<agent::DomainChange> changes;
  auto stop_sub = bus->subscribe<agent::WorkspaceSessionStopNotice>([&](const auto& n) { stop_ids = n.session_ids; });
  auto del_sub = bus->subscribe<agent::WorkspaceSessionDeletedNotice>([&](const auto& n) { deleted_ids = n.session_ids; });
  auto reg_sub = reg->subscribe([&](const agent::DomainChange& c) { changes.push_back(c); });
  auto unknown = reg->deleteSession("nope");
  CHECK(!unknown.ok() && unknown.error().code == "WORKSPACE_UNKNOWN_SESSION");
  auto origin_err = reg->deleteSession("sub-of-creator");
  CHECK(!origin_err.ok() && origin_err.error().code == "WORKSPACE_SESSION_DELETE_ORIGIN");
  CHECK(store->statSession("sub-of-creator").value().has_value());
  auto deleted = reg->deleteSession("root");
  CHECK(deleted.ok());
  const std::vector<std::string> expected{"root", "child-sub", "grand-side", "side-child"};
  if (deleted) {
    CHECK(deleted.value().size() == expected.size());
    CHECK(!deleted.value().empty() && deleted.value().front() == "root");
    std::unordered_set<std::string> got(deleted.value().begin(), deleted.value().end());
    for (const auto& id : expected) CHECK(got.contains(id));
  }
  CHECK(stop_ids.size() == expected.size());
  CHECK(deleted_ids.size() == expected.size());
  CHECK(!changes.empty() && changes.back().kind == "sessions" && changes.back().action == "delete");
  for (const auto& id : expected) {
    auto st = store->statSession(id);
    CHECK(st.ok() && !st.value().has_value());
  }
  CHECK(store->statSession("fork-child").value().has_value());
  CHECK(store->statSession("rewind-child").value().has_value());
  CHECK(store->statSession("other").value().has_value());
  CHECK(store->statSession("creator").value().has_value());
  CHECK(!mgr->findKnownHeader("child-sub").has_value());
  auto snap = reg->snapshot();
  const auto& ws_sessions = snap->workspaces.at(ws_id).session_ids;
  CHECK(std::find(ws_sessions.begin(), ws_sessions.end(), "root") == ws_sessions.end());
  CHECK(std::find(ws_sessions.begin(), ws_sessions.end(), "fork-child") != ws_sessions.end());
  CHECK(std::find(ws_sessions.begin(), ws_sessions.end(), "other") != ws_sessions.end());
  CHECK(std::find(snap->archived_session_ids.begin(), snap->archived_session_ids.end(), "child-sub") == snap->archived_session_ids.end());
  CHECK(snap->pinned_session_ids == std::vector<std::string>({"other"}));
  auto creator_deleted = reg->deleteSession("creator");
  CHECK(creator_deleted.ok());
  CHECK(store->statSession("sub-of-creator").value().has_value() == false);
  // 未被工作区/归档/置顶引用的会话删除：不写盘、不发布快照、不递增 revision。
  const uint64_t orphan_rev = reg->snapshot()->revision;
  const size_t orphan_changes = changes.size();
  make_session("orphan", std::nullopt, std::nullopt);
  auto orphan_deleted = reg->deleteSession("orphan");
  CHECK(orphan_deleted.ok());
  CHECK(reg->snapshot()->revision == orphan_rev && changes.size() == orphan_changes);
  stop_sub.reset();
  del_sub.reset();
  reg_sub.reset();
  TempDir h2;
  agent::WorkspaceRegistry unbound(h2.path);
  CHECK(unbound.open().ok());
  auto unsupported = unbound.deleteSession("root");
  CHECK(!unsupported.ok() && unsupported.error().code == "WORKSPACE_SESSION_DELETE_UNSUPPORTED");
  // 注册表落盘失败时不得发布未持久化的删除结果：快照、revision 与事件保持原样。
  {
    TempDir h3;
    const auto dir3 = h3.path / "proj";
    std::filesystem::create_directories(dir3);
    const std::string cwd3 = utf::wideToUtf8(dir3.wstring());
    auto store3 = std::make_shared<compat::SessionStore>(h3.path / "sessions");
    auto bus3 = std::make_shared<EventBus>();
    auto mgr3 = std::make_shared<agent::SessionManager>(store3, nullptr, nullptr, nullptr, bus3, 4);
    agent::WorkspaceRegistry reg3(h3.path);
    CHECK(reg3.open().ok());
    reg3.bindSessionRuntime(store3, mgr3, bus3);
    auto ws3 = reg3.create(cwd3, "W3");
    CHECK(ws3.ok());
    if (!ws3.ok()) return;
    compat::SessionHeader hdr3;
    hdr3.id = "save-fail-root";
    hdr3.cwd = cwd3;
    hdr3.created_at_ms = 1730000000000LL;
    hdr3.is_seeded = false;
    auto wh3 = store3->createSession(hdr3);
    CHECK(wh3.ok());
    if (wh3) wh3.value().close();
    CHECK(reg3.attachSession(ws3.value().id, "save-fail-root").ok());
    const auto storage = h3.path / "storages" / "workspace.json";
    auto readFile = [](const std::filesystem::path& p) {
      std::ifstream in(p, std::ios::binary);
      std::ostringstream ss;
      ss << in.rdbuf();
      return ss.str();
    };
    const std::string persisted = readFile(storage);
    const uint64_t rev = reg3.snapshot()->revision;
    int events3 = 0;
    auto sub3 = reg3.subscribe([&](const agent::DomainChange&) { ++events3; });
    std::filesystem::permissions(storage, std::filesystem::perms::owner_read,
                                 std::filesystem::perm_options::replace);
    auto failed = reg3.deleteSession("save-fail-root");
    CHECK(!failed.ok() && failed.error().code == "WORKSPACE_SESSION_DELETE_FAILED");
    CHECK(failed.error().message.find("workspace registry save failed") != std::string::npos);
    CHECK(reg3.snapshot()->revision == rev && events3 == 0);
    CHECK(reg3.snapshot()->workspaces.at(ws3.value().id).session_ids ==
          std::vector<std::string>({"save-fail-root"}));
    CHECK(readFile(storage) == persisted);
    std::filesystem::permissions(storage, std::filesystem::perms::owner_all,
                                 std::filesystem::perm_options::replace);
    sub3.reset();
  }
}

std::vector<std::string> schemaNames(const std::vector<dsh::llm::ToolSchema>& schemas) {
  std::vector<std::string> names;
  for (const auto& s : schemas) names.push_back(s.name);
  return names;
}

std::vector<dsh::llm::ToolSchema> makeSchemas(std::initializer_list<std::string> names) {
  std::vector<dsh::llm::ToolSchema> out;
  for (const auto& n : names) {
    dsh::llm::ToolSchema s;
    s.name = n;
    out.push_back(std::move(s));
  }
  return out;
}

void testToolOrderContract() {
  using namespace dsh::agent;
  const std::string rest = std::string(kToolOrderRest);
  CHECK(kToolOrderRest == "<unlisted-tools>");

  const std::vector<std::string> known = {"alpha", "bash", "gamma", "hidden_tool", "zulu"};
  const auto available = makeSchemas({"zulu", "alpha", "gamma"});

  // 未配置：按工具名字典序输出，与注册顺序无关
  auto lex = orderToolSchemas(available, std::nullopt, known);
  CHECK(lex.ok() && schemaNames(lex.value()) == std::vector<std::string>({"alpha", "gamma", "zulu"}));

  // 配置顺序 + rest 处插入未列出可见工具字典序；被限制隐藏的已知工具自然缺席
  auto custom = orderToolSchemas(
      available, std::vector<std::string>{"zulu", rest, "hidden_tool"}, known);
  CHECK(custom.ok() && schemaNames(custom.value()) ==
          std::vector<std::string>({"zulu", "alpha", "gamma"}));

  auto rest_end = orderToolSchemas(available, std::vector<std::string>{"gamma", rest}, known);
  CHECK(rest_end.ok() && schemaNames(rest_end.value()) ==
          std::vector<std::string>({"gamma", "alpha", "zulu"}));

  // 重复工具名、重复 rest、缺少 rest 均为形状错误
  auto dup = validateToolOrder(std::vector<std::string>{"alpha", "alpha", rest});
  CHECK(!dup && dup.error().message.find("more than once") != std::string::npos);
  auto dup_rest = validateToolOrder(std::vector<std::string>{rest, rest});
  CHECK(!dup_rest && dup_rest.error().message.find("more than once") != std::string::npos);
  auto no_rest = validateToolOrder(std::vector<std::string>{"alpha"});
  CHECK(!no_rest && no_rest.error().message.find("rest entry") != std::string::npos);
  auto empty_arr = validateToolOrder(std::vector<std::string>{});
  CHECK(!empty_arr && empty_arr.error().message.find("rest entry") != std::string::npos);

  // provider 返回保留名：无论是否配置 toolOrder 都拒绝
  auto reserved = orderToolSchemas(makeSchemas({rest, "alpha"}), std::nullopt, known);
  CHECK(!reserved && reserved.error().message.find("reserved tool name") != std::string::npos);
  auto reserved_cfg = orderToolSchemas(makeSchemas({rest, "alpha"}),
                                       std::vector<std::string>{rest}, known);
  CHECK(!reserved_cfg && reserved_cfg.error().message.find("reserved tool name") != std::string::npos);

  // 未知工具：单复数与 known tools 字典序（含被限制但已注册的 hidden_tool）与 (none) 空集文案
  auto unk_multi = orderToolSchemas(available, std::vector<std::string>{"wraith", rest, "ghost"}, known);
  CHECK(!unk_multi && unk_multi.error().message ==
      "toolOrder lists unregistered tools \"wraith\", \"ghost\"; known tools: alpha, bash, gamma, hidden_tool, zulu");
  auto unk_single = orderToolSchemas(available, std::vector<std::string>{"ghost", rest}, known);
  CHECK(!unk_single && unk_single.error().message ==
      "toolOrder lists unregistered tool \"ghost\"; known tools: alpha, bash, gamma, hidden_tool, zulu");
  auto unk_none = orderToolSchemas(std::vector<dsh::llm::ToolSchema>{},
                                   std::vector<std::string>{"ghost", rest}, {});
  CHECK(!unk_none && unk_none.error().message ==
      "toolOrder lists unregistered tool \"ghost\"; known tools: (none)");

  // PromptLiveSettings 热更新：非法更新告警并保留上次有效顺序，null 恢复字典序
  PromptLiveSettings live;
  CHECK(live.updateToolOrder(std::vector<std::string>{"beta", rest}));
  CHECK(live.currentToolOrder() == std::vector<std::string>({"beta", rest}));
  CHECK(!live.updateToolOrder(std::vector<std::string>{"gamma"}));
  CHECK(live.currentToolOrder() == std::vector<std::string>({"beta", rest}));
  CHECK(!live.updateToolOrder(std::vector<std::string>{"gamma", "gamma", rest}));
  CHECK(live.currentToolOrder() == std::vector<std::string>({"beta", rest}));
  CHECK(live.updateToolOrder(std::vector<std::string>{"gamma", rest}));
  CHECK(live.currentToolOrder() == std::vector<std::string>({"gamma", rest}));
  CHECK(live.updateToolOrder(std::nullopt));
  CHECK(!live.currentToolOrder().has_value());

  // 自定义预设 JSON 的 toolOrder：合法写入 ResolvedSessionPreset，非法沿用 broken 预设路径
  auto& presets = AgentPresetRegistry::shared();
  const std::string owner = "test-tool-order-bundle";
  presets.unregisterBundlePresets(owner);
  presets.registerBundlePreset(owner, {
      {"id", "tool-order-custom"},
      {"name", "Tool Order Custom"},
      {"base", "standard"},
      {"toolOrder", nlohmann::json::array({"zulu", "<unlisted-tools>"})},
  });
  auto healthy_desc = presets.find("tool-order-custom");
  CHECK(healthy_desc.has_value() && !healthy_desc->isBroken());
  auto resolved = presets.resolveForSession("tool-order-custom", "mock-model");
  CHECK(resolved.tool_order == std::vector<std::string>({"zulu", "<unlisted-tools>"}));

  presets.registerBundlePreset(owner, {
      {"id", "tool-order-bad"},
      {"name", "Tool Order Bad"},
      {"base", "standard"},
      {"toolOrder", nlohmann::json::array({"alpha"})},
  });
  auto broken_desc = presets.find("tool-order-bad");
  CHECK(broken_desc.has_value() && broken_desc->isBroken() &&
        broken_desc->broken_reason.find("rest entry") != std::string::npos);
  presets.unregisterBundlePresets(owner);
  CHECK(!presets.find("tool-order-custom").has_value());
}

}  // namespace

int main() {
  testMultiStepToolLoopAndPlanMode();
  testLruSessionManager();
  testProviderSerialization();
  testSurfacePositionalReplaceAndV4Repair();
  testPhase2LoopMeterPromptAndCompaction();
  testCompactionConfigGates();
  testCompactionRangeAndRecentMessagesB();
  testCompactionCSpecAndSummarizer();
  testBuildToolResultPruneEventsB();
  testFeedbackPersistenceAndAutoApprovalPolicy();
  testPruneIdempotencyAndStrictSnapshotIntegrity();
  testInboxAtomicSteerAndMultimodalSnapshot();
  testWorkspaceV3StorageAndRegistry();
  testWorkspaceRegistryOwnershipAndSessionFlags();
  testWorkspaceSessionDeletion();
  testSessionCreatedNoticeCreatorWorkspace();
  testEnvironmentChangeFollowAndDirectoryAuthorization();
  testSubagentCreatorEnvironmentIsLive();
  testToolOrderContract();

  if (g_failures == 0) {
    std::cout << "[PASS] All M2 dsh_llm & dsh_agent tests passed!\n";
    return 0;
  }
  std::cerr << "[FAIL] " << g_failures << " assertion(s) failed.\n";
  return 1;
}
