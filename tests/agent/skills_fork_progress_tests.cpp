#include "common/test_harness.h"

#include "agent/agent_inbox.h"
#include "agent/agent_loop.h"
#include "agent/dynamic_skill_registry.h"
#include "agent/goal_state.h"
#include "agent/multi/subagent.h"
#include "agent/session_manager.h"
#include "agent/session_repair.h"
#include "agent/system_prompt.h"
#include "base/event_bus.h"
#include "base/thread_pool.h"
#include "base/utf.h"
#include "compat/attachments.h"
#include "compat/credentials.h"
#include "compat/session_store.h"
#include "exec/world/world_registry.h"
#include "llm/provider.h"
#include "net/http_transport.h"
#include "plugin/plugin_context.h"

#include <string>
#include <vector>

namespace {

using namespace dsh;
using namespace dsh::agent;
using dsh::test::ScopedTempDir;

class StubSkillProvider final : public ISkillProvider {
public:
  std::string pid;
  std::vector<DynamicSkillEntry> entries;

  std::string providerId() const override { return pid; }
  std::vector<DynamicSkillEntry> listSkills(const SkillQueryContext& ctx) const override {
    std::vector<DynamicSkillEntry> out;
    for (const auto& e : entries) {
      if (ctx.delegation_depth > 0 && e.name == "subagent-hidden") continue;
      out.push_back(e);
    }
    return out;
  }
};

class CapturingMockProvider final : public llm::ILlmProvider {
public:
  std::vector<std::string> seen_user_texts;

  llm::ProviderInfo info() const override {
    compat::ModelDefinition m;
    m.id = "mock-m";
    m.name = "Mock";
    return {"mock", "Mock", "mock", {m}, 128000};
  }

  Result<void> generateStream(const llm::GenerateRequest& req,
                              const llm::ChunkCallback& cb,
                              std::stop_token) override {
    if (req.on_attempt_started) req.on_attempt_started();
    for (const auto& m : req.messages) {
      if (m.role == llm::Message::Role::User) {
        for (const auto& b : m.content) {
          if (b.type == llm::ContentBlock::Type::Text) seen_user_texts.push_back(b.text);
        }
      }
    }
    cb({llm::StreamChunk::Kind::TextDelta, 10, 0, "done", "", "", std::nullopt, ""});
    cb({llm::StreamChunk::Kind::FinishReason, 12, 0, "", "", "", std::nullopt, "stop"});
    return Result<void>::success();
  }
};

// 1) 4 级技能解析优先级、高优屏蔽低优、双向远端隔离与虚拟扩展回退
void testFourTierSkillResolutionAndRemoteIsolation() {
  ScopedTempDir home("dsh_sk_home_");
  ScopedTempDir ws("dsh_sk_ws_");
  ScopedTempDir extra_dir("dsh_sk_extra_");

  // 同名技能 "shared-skill" 在 4 级均存在：workspace 必须胜出；"hidden-ws" 在工作区禁用模型调用则屏蔽低级同名
  home.writeText("skills/shared-skill/SKILL.md",
                 "---\nname: shared-skill\ndescription: global tier\n---\nGLOBAL_BODY");
  home.writeText("skills/global-only/SKILL.md",
                 "---\nname: global-only\ndescription: only global\n---\nGLOBAL_ONLY_BODY");
  home.writeText("skills/shadowed/SKILL.md",
                 "---\nname: shadowed\ndescription: global shadowed\n---\nSHOULD_NOT_LEAK");
  ws.writeText(".dsh/skills/shared-skill/SKILL.md",
               "---\nname: shared-skill\ndescription: workspace tier\n---\nWORKSPACE_BODY");
  ws.writeText(".dsh/skills/shadowed/SKILL.md",
               "---\nname: shadowed\ndescription: ws disabled\ndisable-model-invocation: true\n---\nWS_DISABLED");
  const auto extra_md = extra_dir.writeText(
      "extra-disk/SKILL.md", "---\nname: extra-disk\ndescription: extra disk skill\n---\nEXTRA_DISK_BODY");

  auto dyn = std::make_shared<DynamicSkillRegistry>();
  auto prov = std::make_shared<StubSkillProvider>();
  prov->pid = "stub-dyn";
  DynamicSkillEntry dyn_shared;
  dyn_shared.name = "shared-skill";
  dyn_shared.description = "dynamic tier";
  dyn_shared.provider_id = "stub-dyn";
  dyn_shared.load_markdown = []() { return std::optional<std::string>("DYNAMIC_BODY"); };
  DynamicSkillEntry dyn_local_dir;
  dyn_local_dir.name = "dyn-local-dir";
  dyn_local_dir.description = "local dir dynamic";
  dyn_local_dir.provider_id = "stub-dyn";
  dyn_local_dir.resource_dir = extra_dir.path;
  dyn_local_dir.load_markdown = []() { return std::optional<std::string>("DYN_LOCAL_DIR_BODY"); };
  DynamicSkillEntry dyn_virtual;
  dyn_virtual.name = "dyn-virtual";
  dyn_virtual.description = "remote-safe dynamic";
  dyn_virtual.provider_id = "stub-dyn";
  dyn_virtual.load_markdown = []() { return std::optional<std::string>("DYN_VIRTUAL_BODY"); };
  prov->entries = {dyn_shared, dyn_local_dir, dyn_virtual};
  auto reg = dyn->registerProviderScoped(prov);

  std::vector<compat::SkillDescriptor> extra_skills;
  compat::SkillDescriptor extra_disk_desc;
  extra_disk_desc.name = "extra-disk";
  extra_disk_desc.description = "extra disk skill";
  extra_disk_desc.skill_md_path = extra_md;
  extra_skills.push_back(extra_disk_desc);

  // 无磁盘路径的虚拟扩展描述符（复用内置虚拟技能 dsh-doc）
  compat::SkillDescriptor extra_virtual_doc;
  extra_virtual_doc.name = "dsh-doc";
  extra_virtual_doc.description = "virtual dsh-doc";
  extra_virtual_doc.user_invocable = true;
  extra_skills.push_back(extra_virtual_doc);

  // 本地目录收集：workspace > dynamic > extra/builtin > global，且 shadowed 被高优屏蔽
  SkillCatalogOptions local_opts;
  local_opts.dsh_home = home.path;
  local_opts.workspace_root = ws.path;
  local_opts.dynamic_skills = dyn.get();
  local_opts.extra_skills = &extra_skills;
  auto local_list = collectOrderedSessionSkills(local_opts);
  auto findIn = [](const std::vector<compat::SkillDescriptor>& list, std::string_view name)
      -> const compat::SkillDescriptor* {
    for (const auto& s : list) if (s.name == name) return &s;
    return nullptr;
  };
  DSH_CHECK(findIn(local_list, "shared-skill") != nullptr &&
            findIn(local_list, "shared-skill")->description == "workspace tier");
  DSH_CHECK(findIn(local_list, "dyn-local-dir") != nullptr);
  DSH_CHECK(findIn(local_list, "dyn-virtual") != nullptr);
  DSH_CHECK(findIn(local_list, "extra-disk") != nullptr);
  DSH_CHECK(findIn(local_list, "global-only") != nullptr);
  DSH_CHECK(findIn(local_list, "shadowed") == nullptr);

  // 本地正文解析：workspace 赢 shared-skill；shadowed 模型调用被拒绝且不回退 global
  std::string err;
  auto r_shared = resolveSkillContentForSession("shared-skill", home.path, ws.path, dyn, true, false, {}, &err, &extra_skills);
  DSH_CHECK(r_shared.has_value() && r_shared->raw_content.find("WORKSPACE_BODY") != std::string::npos);
  auto r_shadowed = resolveSkillContentForSession("shadowed", home.path, ws.path, dyn, true, false, {}, &err, &extra_skills);
  DSH_CHECK(!r_shadowed.has_value() && !err.empty());

  // 双向远端隔离：即使 allow_local_disk_skills=true，只要 query_ctx.is_remote_host=true 就绝不暴露本地磁盘或带本地目录的动态技能
  SkillQueryContext remote_ctx{0, true, "s-remote"};
  SkillCatalogOptions remote_opts = local_opts;
  remote_opts.query_ctx = remote_ctx;
  auto remote_list = collectOrderedSessionSkills(remote_opts);
  DSH_CHECK(findIn(remote_list, "global-only") == nullptr);
  DSH_CHECK(findIn(remote_list, "extra-disk") == nullptr);
  DSH_CHECK(findIn(remote_list, "dyn-local-dir") == nullptr);
  DSH_CHECK(findIn(remote_list, "dyn-virtual") != nullptr);

  auto r_remote_global = resolveSkillContentForSession(
      "global-only", home.path, ws.path, dyn, /*allow_local_disk_skills=*/true, false, remote_ctx, nullptr, &extra_skills);
  DSH_CHECK(!r_remote_global.has_value());
  auto r_remote_extra_disk = resolveSkillContentForSession(
      "extra-disk", home.path, ws.path, dyn, /*allow_local_disk_skills=*/true, false, remote_ctx, nullptr, &extra_skills);
  DSH_CHECK(!r_remote_extra_disk.has_value());
  auto r_remote_local_dir = resolveSkillContentForSession(
      "dyn-local-dir", home.path, ws.path, dyn, /*allow_local_disk_skills=*/true, false, remote_ctx, nullptr, &extra_skills);
  DSH_CHECK(!r_remote_local_dir.has_value());
  auto r_remote_dyn = resolveSkillContentForSession(
      "dyn-virtual", home.path, ws.path, dyn, /*allow_local_disk_skills=*/true, false, remote_ctx, nullptr, &extra_skills);
  DSH_CHECK(r_remote_dyn.has_value());
  if (r_remote_dyn.has_value()) {
    DSH_CHECK(r_remote_dyn->resource_path.empty());
    DSH_CHECK(r_remote_dyn->rendered_xml.find("provider \"stub-dyn\"") != std::string::npos);
  }

  // 无磁盘路径的虚拟扩展描述符（dsh-doc）在远端不尝试打开空路径，而是落入内置虚拟正文解析
  auto r_remote_doc = resolveSkillContentForSession(
      "dsh-doc", home.path, ws.path, dyn, /*allow_local_disk_skills=*/false, true, remote_ctx, nullptr, &extra_skills);
  DSH_CHECK(r_remote_doc.has_value() && r_remote_doc->is_builtin && !r_remote_doc->raw_content.empty());
}

// 2) BundledSkillProvider 委托深度过滤：子智能体不可见主会话独占技能 official-plugins / personalized-pages
void testBundledSkillProviderSubagentFilter() {
  ScopedTempDir home("dsh_bsp_home_");
  auto tools = std::make_shared<ToolRegistry>();
  plugin::PluginScope scope;
  plugin::PluginHostServices host;
  host.tools = tools;
  host.dsh_home = home.path;
  plugin::PluginContext ctx("test-bundled", nlohmann::json::object(), host, scope);

  compat::SkillDescriptor official_sk;
  official_sk.name = "official-plugins";
  official_sk.description = "Main session official plugin guide";
  official_sk.skill_md_path = home.writeText("bundled/official-plugins/SKILL.md", "OFFICIAL_MD");
  ctx.registerBundledSkill(official_sk);

  compat::SkillDescriptor normal_sk;
  normal_sk.name = "normal-bundled";
  normal_sk.description = "Shared skill";
  normal_sk.skill_md_path = home.writeText("bundled/normal-bundled/SKILL.md", "NORMAL_MD");
  ctx.registerBundledSkill(normal_sk);

  auto dyn = tools->dynamicSkills();
  DSH_CHECK(dyn != nullptr);
  DSH_CHECK(dyn->findByName("official-plugins", SkillQueryContext{0, false, "s1"}).has_value());
  DSH_CHECK(!dyn->findByName("official-plugins", SkillQueryContext{1, false, "s1-child"}).has_value());
  DSH_CHECK(dyn->findByName("normal-bundled", SkillQueryContext{1, false, "s1-child"}).has_value());
}

// 3) Fork 状态重置与 SubagentCoordinator::forkChild：父会话未消费排队消息绝不被子智能体继承执行
void testForkResetEventsAndSubagentForkChild() {
  // 通过生产 AgentInbox 构造规范 agent/inbox/spliced 排队事件，确保与真实落盘格式 100% 一致
  AgentInbox src_inbox;
  llm::Message queued_msg;
  queued_msg.id = "q-parent";
  queued_msg.role = llm::Message::Role::User;
  queued_msg.content.push_back({llm::ContentBlock::Type::Text, "PARENT_SECRET_QUEUED_PROMPT"});
  auto [qid, inbox_ev] = src_inbox.enqueueWithEvent(queued_msg, InboxQueueKind::NextTurn, 100);
  (void)qid;
  inbox_ev.seq = 1;

  // 3a) computeForkResetEvents：普通分支仅清 inbox；sidechat 额外清 Plan/Todo 并递增 Goal revision
  GoalRecord active_goal;
  active_goal.id = "g1";
  active_goal.objective = "Ship release";
  active_goal.status = "active";
  active_goal.revision = 3;
  std::vector<compat::SessionEvent> seed = {
      inbox_ev,
      {"plan/mode", 2, 101, {{"active", true}}},
      {"todo/write", 3, 102, {{"todos", nlohmann::json::array({{{"id", "t1"}, {"content", "x"}, {"status", "pending"}}})}}},
      {"goal/change", 4, 103, buildGoalChangeSnapshotData("create", active_goal, 103)},
  };

  auto normal_resets = computeForkResetEvents(seed, 5, 200, /*is_sidechat=*/false);
  DSH_CHECK(normal_resets.size() == 1);
  if (!normal_resets.empty()) {
    DSH_CHECK(normal_resets[0].type == "agent/inbox/spliced");
    DSH_CHECK(normal_resets[0].data.value("removedCount", 0) == 1);
  }

  auto side_resets = computeForkResetEvents(seed, 5, 200, /*is_sidechat=*/true);
  bool saw_inbox = false, saw_plan = false, saw_todo = false, saw_goal = false;
  for (const auto& ev : side_resets) {
    if (ev.type == "agent/inbox/spliced" && ev.data.value("removedCount", 0) == 1) saw_inbox = true;
    if (ev.type == "plan/mode" && ev.data.value("active", true) == false) saw_plan = true;
    if (ev.type == "todo/write" && ev.data.contains("todos") && ev.data["todos"].empty()) saw_todo = true;
    if (ev.type == "goal/change" && ev.data.value("operation", std::string{}) == "clear" &&
        ev.data.contains("cleared") && ev.data["cleared"].value("revision", 0) == 4) {
      saw_goal = true;
    }
  }
  DSH_CHECK(saw_inbox && saw_plan && saw_todo && saw_goal);

  // 3b) 端到端 SubagentCoordinator::forkChild（含嵌套分叉场景）：
  // 隔离 DSH_HOME 避免触碰宿主机 ~/.dsh；验证父会话含历史 session/end-seed 与未消费排队消息时：
  // 1) inherited_event_count 指向最后一条 session/end-seed { inherited: true }（而非首条）；
  // 2) 子智能体绝不继承并执行父会话排队消息 M1
  ScopedTempDir tmp("dsh_fork_sub_");
  dsh::test::ScopedEnvVar env_dsh_home("DSH_HOME", utf::wideToUtf8(tmp.path.wstring()));
  auto store = std::make_shared<compat::SessionStore>(tmp.path / "sessions");
  auto att = std::make_shared<compat::AttachmentStore>(tmp.path);
  auto creds = std::make_shared<compat::CredentialStore>(tmp.path);
  std::shared_ptr<net::IHttpTransport> http = net::createDefaultHttpTransport();
  auto providers = std::make_shared<llm::ProviderRegistry>(http, creds);
  auto mock = std::make_shared<CapturingMockProvider>();
  providers->registerProvider(mock, true);
  auto tools = std::make_shared<ToolRegistry>();
  auto worlds = std::make_shared<exec::WorldRegistry>(SandboxMode::DangerFullAccess);
  auto smgr = std::make_shared<SessionManager>(store, providers, tools, att, nullptr, 4);
  smgr->setWorldResolver([w = worlds](std::string_view sid, std::string_view ws) {
    return w->resolve(sid, ws);
  });

  compat::SessionHeader ph;
  ph.id = "parent-sess";
  ph.created_at_ms = 1000;
  ph.cwd = utf::wideToUtf8(tmp.path.wstring());
  ph.is_seeded = true;

  compat::SessionEvent user_msg_ev{
      "user/message", 2, 1002,
      {{"id", "m0"}, {"content", nlohmann::json::array({{{"type", "text"}, {"text", "turn1"}}})}}};
  user_msg_ev.surface_op = true;

  compat::SessionEvent parent_inbox_ev = inbox_ev;
  parent_inbox_ev.seq = 3;
  std::vector<compat::SessionEvent> parent_evs = {
      // 模拟父会话本身也是分叉产生的（含较早一条 session/end-seed）
      {"session/end-seed", 0, 1000, {{"inherited", true}}},
      {"turn/start", 1, 1001, {{"turn", 1}}},
      user_msg_ev,
      parent_inbox_ev,
      {"turn/end", 4, 1004, {{"turn", 1}, {"reason", {{"kind", "completed"}}}}},
      {"turn/start", 5, 1005, {{"turn", 2}}},
  };

  AgentOptions opts;
  opts.selection = {"mock", "mock-m", "off", 1024};
  opts.workspace_root = ph.cwd.value_or("");
  {
    compat::SessionCreateOptions parent_opts;
    parent_opts.inherited_event_count = 0;
    auto persisted = store->createSession(ph, parent_evs, parent_opts);
    DSH_CHECK(persisted.ok());
    if (persisted) persisted.value().close();
  }
  SubagentCoordinator coord(smgr, 3);
  auto child_res = coord.forkChild(ph, parent_evs, opts);
  DSH_CHECK(child_res.ok());
  if (child_res.ok()) {
    auto child = child_res.value();
    // 开放 turn 内无活动 step 时取全部父事件（0..5 共 6 条），新 end-seed 位于下标 6（其后还有收口与 inbox 清理事件）
    DSH_CHECK(child->options().inherited_event_count == 6);
    child->enqueueMessage("DELEGATED_CHILD_TASK_ONLY");
    DSH_CHECK(child->runPendingTurns().ok());
    bool saw_delegated = false;
    bool leaked_parent_queue = false;
    for (const auto& t : mock->seen_user_texts) {
      if (t.find("DELEGATED_CHILD_TASK_ONLY") != std::string::npos) saw_delegated = true;
      if (t.find("PARENT_SECRET_QUEUED_PROMPT") != std::string::npos) leaked_parent_queue = true;
    }
    DSH_CHECK(saw_delegated);
    DSH_CHECK(!leaked_parent_queue);
  }
}

// 4) disable_progress_updates 系统提示词段落开关
void testDisableProgressUpdatesPromptGating() {
  SystemPromptAssemblyInput in;
  in.preset = AgentPresetRegistry::shared().resolveForSession("standard", "deepseek-v4.1-flash");
  in.selection = {"deepseek-official", "deepseek-v4.1-flash", "off", 4096};
  in.workspace_root = "C:/workspace";

  auto hasProgressSection = [](const std::vector<PromptSectionSpec>& secs) {
    for (const auto& s : secs) {
      if (s.order == SectionOrders::kBehaviorProgressUpdates || s.name.find("progress") != std::string::npos) {
        return true;
      }
    }
    return false;
  };

  in.disable_progress_updates = false;
  DSH_CHECK(hasProgressSection(collectActivePromptSections(in)));

  in.disable_progress_updates = true;
  DSH_CHECK(!hasProgressSection(collectActivePromptSections(in)));
}

}  // namespace

int main() {
  dsh::test::initConsoleUtf8();
  DSH_RUN_CASE("4-tier skill resolution & remote isolation", testFourTierSkillResolutionAndRemoteIsolation);
  DSH_RUN_CASE("BundledSkillProvider subagent delegation filter", testBundledSkillProviderSubagentFilter);
  DSH_RUN_CASE("Fork reset events & SubagentCoordinator::forkChild", testForkResetEventsAndSubagentForkChild);
  DSH_RUN_CASE("disable_progress_updates prompt section gating", testDisableProgressUpdatesPromptGating);
  return dsh::test::finishAndReturn("dsh_skills_fork_progress_tests");
}
