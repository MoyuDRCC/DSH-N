#include "common/test_harness.h"

#include "agent/interaction.h"
#include "agent/session_manager.h"
#include "agent/tool.h"
#include "base/event_bus.h"
#include "base/thread_pool.h"
#include "compat/attachments.h"
#include "compat/config_store.h"
#include "compat/credentials.h"
#include "compat/session_store.h"
#include "exec/world/world_registry.h"
#include "llm/provider.h"
#include "net/http_transport.h"
#include "plugin/desktop/cua/cua_runtime_hub.h"
#include "plugin/desktop/cua/cua_types.h"
#include "plugin/desktop/desktop_builtins.h"
#include "plugin/plugin_manager.h"
#include "plugin/services/cua_service.h"

#include <nlohmann/json.hpp>

#include <string>
#include <vector>

namespace {

using namespace dsh;
using namespace dsh::plugin::cua;
using dsh::test::ScopedTempDir;

// 可编程交互桩：按 semantic option id 精确作答，验证结构化 JSON detail 与首次引导契约
class ScriptedConsentGate final : public agent::IUserInteractionGate {
public:
  std::string next_choice_id;
  bool simulate_timeout = false;
  int first_use_prompts = 0;
  int approval_prompts = 0;
  std::vector<agent::UserQuestionItem> last_questions;

  agent::UserQuestionResponse askQuestions(
      std::string_view /*session_id*/,
      std::string_view call_id,
      const std::vector<agent::UserQuestionItem>& questions,
      std::stop_token /*stop*/) override {
    last_questions = questions;
    agent::UserQuestionResponse resp;
    if (questions.size() == 1 && call_id.empty() && agent::isCuaFirstUseQuestionItem(questions[0])) {
      ++first_use_prompts;
      resp.dismissed_by_user = true;
      resp.answers.push_back({std::string(agent::kCuaFirstUseAck)});
      return resp;
    }
    ++approval_prompts;
    if (simulate_timeout) {
      resp.cancelled = true;
      resp.timed_out = true;
      return resp;
    }
    resp.dismissed_by_user = true;
    // 优先按稳定语义 option.id 查找对应标签，覆盖语义 ID 往返链路
    std::string chosen_label = next_choice_id;
    if (!questions.empty()) {
      for (const auto& opt : questions[0].options) {
        if (opt.id == next_choice_id) {
          chosen_label = opt.label;
          break;
        }
      }
    }
    resp.answers.push_back({chosen_label});
    return resp;
  }
};

CuaAppInfo makeNotepadAumidApp() {
  // 使用真实 Windows makeAppId 规范前缀格式（"aumid:..."）校验无二次前缀拼接的别名闭包
  CuaAppInfo a;
  a.app_id = "aumid:microsoft.windowsnotepad_8wekyb3d8bbwe!app";
  a.display_name = "Notepad";
  a.exe_path = "C:\\Windows\\System32\\notepad.exe";
  a.aumid = "Microsoft.WindowsNotepad_8wekyb3d8bbwe!App";
  return a;
}

// 1) 首次使用引导（first-use）只弹窗一次并跨实例持久化；子智能体绝不触发首次引导
void testFirstUseNoticePersistenceAndSubagentGuard() {
  ScopedTempDir dir("dsh_cua_fu_");
  const auto app = makeNotepadAumidApp();
  ScriptedConsentGate gate;
  gate.next_choice_id = "allow_once";

  {
    CuaConsentManager mgr(dir.path);
    // 子智能体调用（delegation_depth=1）不得触发首次引导，也不得在子会话弹窗
    auto child_res = mgr.ensureAppAuthorized("child-1", "c1", 1, app, &gate, {});
    DSH_CHECK(!child_res.ok());
    DSH_CHECK(gate.first_use_prompts == 0 && gate.approval_prompts == 0);

    // 主会话首次访问：先弹 first-use，再弹应用授权（验证结构化 JSON detail 与稳定 option.id）
    auto main_res = mgr.ensureAppAuthorized("root-1", "c2", 0, app, &gate, {});
    DSH_CHECK(main_res.ok());
    DSH_CHECK(gate.first_use_prompts == 1 && gate.approval_prompts == 1);
    DSH_CHECK(gate.last_questions.size() == 1);
    if (!gate.last_questions.empty()) {
      const auto& q = gate.last_questions[0];
      DSH_CHECK(q.intent_kind == "cua-app-approval");
      auto det = nlohmann::json::parse(q.detail, nullptr, false);
      DSH_CHECK(det.is_object() && det.value("app_name", std::string{}) == "Notepad");
      bool has_allow_once = false, has_deny_always = false;
      for (const auto& opt : q.options) {
        if (opt.id == "allow_once") has_allow_once = true;
        if (opt.id == "deny_always") has_deny_always = true;
      }
      DSH_CHECK(has_allow_once && has_deny_always);
    }
  }

  // 重新实例化管理器后不应再次弹出首次使用引导
  {
    CuaConsentManager mgr2(dir.path);
    auto r2 = mgr2.ensureAppAuthorized("root-2", "c3", 0, app, &gate, {});
    DSH_CHECK(r2.ok());
    DSH_CHECK(gate.first_use_prompts == 1);  // 仍为 1
    DSH_CHECK(gate.approval_prompts == 2);
  }
}

// 2) allow_all_apps / allow_all_in_session 下显式 revokeApp 严格拦截（拒绝优先）且 AUMID<->exe 别名闭包撤销
void testDenyPrecedenceAllowAllAndTransitiveAliasClosure() {
  ScopedTempDir dir("dsh_cua_deny_");
  CuaConsentManager mgr(dir.path);
  CuaConfig cfg;
  cfg.allow_all_apps = true;
  mgr.setConfig(cfg);

  const auto app = makeNotepadAumidApp();
  ScriptedConsentGate gate;
  // allow_all_apps=true 下直接签发句柄（首次引导前无互动门禁时跳过）
  auto h1 = mgr.ensureAppAuthorized("s1", "c1", 0, app, nullptr, {});
  DSH_CHECK(h1.ok());
  DSH_CHECK(mgr.resolveAuthorizedApp("s1", h1.value()).ok());

  // 关键边界：按真实 Windows makeAppId 规范 exe 前缀别名撤销 AUMID 授权 —— 必须命中传递闭包且不二次拼前缀
  mgr.revokeApp("s1", "exe:c:\\windows\\system32\\notepad.exe");
  DSH_CHECK(!mgr.resolveAuthorizedApp("s1", h1.value()).ok());
  auto h2 = mgr.ensureAppAuthorized("s1", "c2", 0, app, &gate, {});
  DSH_CHECK(!h2.ok() && h2.error().code == "APP_ACCESS_DENIED");

  // 解除拒绝（同样使用规范 exe: 前缀别名）后恢复 allow_all_apps 放行
  mgr.clearRefusal("s1", "exe:c:\\windows\\system32\\notepad.exe");
  auto h3 = mgr.ensureAppAuthorized("s1", "c3", 0, app, nullptr, {});
  DSH_CHECK(h3.ok());
}

// 3) 委托子会话共享根会话授权、父会话 revokeApp / clearRefusal 同步传播至子会话，且展示列表严格拒绝优先
void testDelegatedChildPropagationAndListDenyFirst() {
  ScopedTempDir dir("dsh_cua_del_");
  CuaConsentManager mgr(dir.path);
  mgr.setRootSessionResolver([](std::string_view sid) -> std::string {
    if (sid == "child-a") return "root-a";
    return std::string(sid);
  });

  const auto app = makeNotepadAumidApp();
  ScriptedConsentGate gate;
  gate.next_choice_id = "allow_once";

  // 根会话获批后，委托子会话 child-a 无需弹窗即可共享授权
  auto r_root = mgr.ensureAppAuthorized("root-a", "c1", 0, app, &gate, {});
  DSH_CHECK(r_root.ok());
  auto r_child = mgr.ensureAppAuthorized("child-a", "c2", 1, app, &gate, {});
  DSH_CHECK(r_child.ok() && gate.approval_prompts == 1);

  // 父会话撤销：子会话已有句柄与后续授权必须同步失效
  mgr.revokeApp("root-a", app.app_id);
  DSH_CHECK(!mgr.resolveAuthorizedApp("root-a", r_root.value()).ok());
  DSH_CHECK(!mgr.resolveAuthorizedApp("child-a", r_child.value()).ok());
  DSH_CHECK(!mgr.ensureAppAuthorized("child-a", "c3", 1, app, &gate, {}).ok());

  // 父会话 clearRefusal 必须同步清除委托子会话中的 Denied 记录
  mgr.clearRefusal("root-a", app.app_id);
  auto r_root2 = mgr.ensureAppAuthorized("root-a", "c4", 0, app, &gate, {});
  DSH_CHECK(r_root2.ok());
  auto r_child2 = mgr.ensureAppAuthorized("child-a", "c5", 1, app, &gate, {});
  DSH_CHECK(r_child2.ok());

  // 跨会话 allow_always 与已有会话 allow_once 合并：必须保留 persistent=true 标记
  ScriptedConsentGate allow_always_gate;
  allow_always_gate.next_choice_id = "allow_always";
  CuaAppInfo exe_only_alias;
  exe_only_alias.app_id = "exe:c:\\windows\\system32\\notepad.exe";
  exe_only_alias.display_name = "Notepad";
  exe_only_alias.exe_path = "C:\\Windows\\System32\\notepad.exe";
  DSH_CHECK(mgr.ensureAppAuthorized("sess-persist-allow", "c5b", 0, exe_only_alias, &allow_always_gate, {}).ok());
  {
    const auto merged_allow = mgr.listSessionDecisions("root-a");
    DSH_CHECK(merged_allow.size() == 1);
    if (!merged_allow.empty()) {
      DSH_CHECK(merged_allow[0].state == plugin::CuaAppDecisionState::Allowed);
      DSH_CHECK(merged_allow[0].persistent == true);
      // 通过合并后展示行的 AUMID 别名调用 resetSavedAppDecision，必须经由活跃会话传递闭包清理 exe 持久化授权
      mgr.resetSavedAppDecision(merged_allow[0].app_id);
    }
    DSH_CHECK(mgr.listSavedAppDecisions().empty());
    const auto after_reset = mgr.listSessionDecisions("root-a");
    DSH_CHECK(after_reset.size() == 1 && !after_reset[0].persistent);
  }

  // 跨会话 deny_always 覆盖已有会话 allow_once：listSessionDecisions 与 listSavedAppDecisions 均须呈现唯一 Denied 行
  ScriptedConsentGate deny_gate;
  deny_gate.next_choice_id = "deny_always";
  auto d_res = mgr.ensureAppAuthorized("sess-other", "c6", 0, exe_only_alias, &deny_gate, {});
  DSH_CHECK(!d_res.ok());

  const auto s_list = mgr.listSessionDecisions("root-a");
  DSH_CHECK(s_list.size() == 1);
  if (!s_list.empty()) {
    DSH_CHECK(s_list[0].state == plugin::CuaAppDecisionState::Denied);
  }
  const auto saved = mgr.listSavedAppDecisions();
  DSH_CHECK(saved.size() == 1 && saved[0].state == plugin::CuaAppDecisionState::Denied);

  // 持久拒绝快速路径命中同时携带 {aumid, exe} 的应用后，必须将新发现的 aumid 别名归并落盘；
  // 即使后续新会话在 allow_all_apps=true 下仅以 aumid 查询，仍必须保持拒绝
  DSH_CHECK(!mgr.ensureAppAuthorized("sess-absorb", "c7", 0, app, &deny_gate, {}).ok());
  CuaConsentManager mgr_reloaded(dir.path);
  CuaConfig allow_all_cfg;
  allow_all_cfg.allow_all_apps = true;
  mgr_reloaded.setConfig(allow_all_cfg);
  CuaAppInfo aumid_only;
  aumid_only.app_id = app.app_id;
  aumid_only.display_name = "Notepad";
  aumid_only.aumid = app.aumid;
  DSH_CHECK(!mgr_reloaded.ensureAppAuthorized("sess-after-reload", "c8", 0, aumid_only, nullptr, {}).ok());
}

// 4) 本机系统键鼠二次审批（system-input）与 64 位 approval_timeout_ms 防溢出上限夹紧
void testSystemInputApprovalAnd64BitTimeoutClamp() {
  ScopedTempDir dir("dsh_cua_sys_");
  CuaConsentManager mgr(dir.path);

  // 放开配置后：子智能体直接拒绝且不弹窗；主会话弹窗一次并缓存，且清理会话后需重审
  ScriptedConsentGate gate;
  gate.next_choice_id = "allow_session";
  CuaConfig cfg;
  cfg.block_system_input = false;
  mgr.setConfig(cfg);
  DSH_CHECK(!mgr.ensureSystemInputAuthorized("child", "k2", 1, &gate, {}).ok());
  DSH_CHECK(gate.approval_prompts == 0);

  auto ok1 = mgr.ensureSystemInputAuthorized("s1", "k3", 0, &gate, {});
  DSH_CHECK(ok1.ok() && gate.approval_prompts == 1);
  auto ok2 = mgr.ensureSystemInputAuthorized("s1", "k4", 0, &gate, {});
  DSH_CHECK(ok2.ok() && gate.approval_prompts == 1);

  mgr.clearSession("s1");
  gate.next_choice_id = "deny";
  auto denied = mgr.ensureSystemInputAuthorized("s1", "k5", 0, &gate, {});
  DSH_CHECK(!denied.ok() && denied.error().code == "SYSTEM_INPUT_DENIED");

  // 验证 computer-use 插件解析超大 64 位 approval_timeout_ms（> INT_MAX）时夹紧到 600'000 而非回绕为 0
  ScopedTempDir pdir("dsh_cua_plug_");
  ThreadPool pool{2};
  auto bus = std::make_shared<EventBus>();
  std::shared_ptr<net::IHttpTransport> http = net::createDefaultHttpTransport();
  auto store = std::make_shared<compat::SessionStore>(pdir.path / "sessions");
  auto att = std::make_shared<compat::AttachmentStore>(pdir.path);
  auto creds = std::make_shared<compat::CredentialStore>(pdir.path);
  auto providers = std::make_shared<llm::ProviderRegistry>(http, creds);
  auto tools = std::make_shared<agent::ToolRegistry>();
  auto slash = std::make_shared<agent::SlashCommandRegistry>();
  auto worlds = std::make_shared<exec::WorldRegistry>(agent::SandboxMode::WorkspaceWrite);
  auto smgr = std::make_shared<agent::SessionManager>(store, providers, tools, att, bus, 4);

  plugin::PluginHostServices host;
  host.bus = bus;
  host.tools = tools;
  host.slash_commands = slash;
  host.providers = providers;
  host.session_mgr = smgr;
  host.session_store = store;
  host.worlds = worlds;
  host.http = http;
  host.thread_pool = &pool;
  host.dsh_home = pdir.path;

  plugin::PluginManager pmgr(std::move(host));
  plugin::registerDesktopBuiltinPlugins(pmgr);
  pmgr.startAll();
  DSH_CHECK(pmgr.setPluginEnabled("computer-use", true).ok());
  // 校验 uint64 > INT64_MAX（如 UINT64_MAX）在 jsonInt64Or / jsonIntOr 中饱和至上限，不回绕为负
  const nlohmann::json huge_u64 = {{"v", uint64_t{18446744073709551615ULL}}};
  DSH_CHECK(llm::jsonInt64Or(huge_u64, "v", 0) == std::numeric_limits<int64_t>::max());
  DSH_CHECK(llm::jsonIntOr(huge_u64, "v", 0) == std::numeric_limits<int>::max());

  // 3,000,000,000 超出 32 位 int 上限：若截断会变成负数并被误夹紧为 0（禁用超时），正确应夹紧至 600,000
  DSH_CHECK(pmgr.updatePluginConfig("computer-use", {{"approval_timeout_ms", int64_t{3'000'000'000LL}}}).ok());
  auto info = pmgr.getPluginInfo("computer-use");
  DSH_CHECK(info.has_value() && info->manifest.user_toggleable);

  // 通过真实 computer_use 工具验证：
  // 1) 首轮刚确认过 first-use 时同次授权 blocking_timeout_ms=0（用户在场不倒计时）；
  // 2) 第二次授权不再经 first-use，blocking_timeout_ms 必须为 600,000（而非 32 位截断回绕后的 0）
  auto cua_tool = tools->find("computer_use");
  DSH_CHECK(cua_tool != nullptr);
  if (cua_tool) {
    ScriptedConsentGate timeout_gate;
    timeout_gate.next_choice_id = "deny_once";
    agent::ToolExecutionContext tctx;
    tctx.session_id = "s-timeout-check";
    tctx.call_id = "call-to-1";
    tctx.interaction = &timeout_gate;
    (void)cua_tool->execute({{"action", "get_app"}, {"selector", "C:\\Windows\\System32\\notepad.exe"}}, tctx);
    DSH_CHECK(timeout_gate.first_use_prompts == 1 && timeout_gate.approval_prompts == 1);
    DSH_CHECK(timeout_gate.last_questions.size() == 1 && timeout_gate.last_questions[0].blocking_timeout_ms == 0);

    tctx.session_id = "s-timeout-check-2";
    tctx.call_id = "call-to-2";
    (void)cua_tool->execute({{"action", "get_app"}, {"selector", "C:\\Windows\\System32\\charmap.exe"}}, tctx);
    DSH_CHECK(timeout_gate.first_use_prompts == 1 && timeout_gate.approval_prompts == 2);
    DSH_CHECK(timeout_gate.last_questions.size() == 1 && timeout_gate.last_questions[0].blocking_timeout_ms == 600'000);
  }
}

// 5) 跨会话 deny_always 同步吊销其他活跃会话的既有句柄并触发 on_revoke；宿主机远端快照有效表随撤销同步失效
void testCrossSessionDenyAlwaysAndRemoteSnapInvalidation() {
  ScopedTempDir dir("dsh_cua_xdeny_");
  const auto app = makeNotepadAumidApp();
  CuaConsentManager mgr(dir.path);
  mgr.setConfig(CuaConfig{});

  std::vector<std::string> revoked_sids;
  mgr.bindRevokeCallback([&](std::string_view sid) { revoked_sids.emplace_back(sid); });

  ScriptedConsentGate gate;
  gate.next_choice_id = "allow_once";
  auto h_a = mgr.ensureAppAuthorized("sess-a", "c-1", 0, app, &gate, {});
  DSH_CHECK(h_a.ok());
  DSH_CHECK(mgr.resolveAuthorizedApp("sess-a", *h_a).ok());

  // 在另一会话 sess-b 选择跨会话始终拒绝，必须立即吊销 sess-a 的句柄并回调 on_revoke("sess-a")
  gate.next_choice_id = "deny_always";
  auto h_b = mgr.ensureAppAuthorized("sess-b", "c-2", 0, app, &gate, {});
  DSH_CHECK(!h_b.ok());
  DSH_CHECK(!mgr.resolveAuthorizedApp("sess-a", *h_a).ok());
  DSH_CHECK(std::find(revoked_sids.begin(), revoked_sids.end(), "sess-a") != revoked_sids.end());

  // 验证宿主机远端 UIA 快照有效表在撤销/黑名单变更时同步失效，且并发在途 get_state 不会写入过期快照
  CuaRuntimeHub hub(dir.path);
  const uint64_t ep0 = hub.remoteSnapshotEpoch();
  hub.recordRemoteSnapshot("sess-a", "snap-1", ep0);
  DSH_CHECK(hub.isRemoteSnapshotValid("sess-a", "snap-1"));
  DSH_CHECK(hub.isRemoteSnapshotValid("sess-a", ""));
  DSH_CHECK(!hub.isRemoteSnapshotValid("sess-a", "snap-999"));

  hub.invalidateRemoteSnapshots("sess-a");
  DSH_CHECK(!hub.isRemoteSnapshotValid("sess-a", "snap-1"));
  DSH_CHECK(!hub.isRemoteSnapshotValid("sess-a", ""));
  // 持有旧纪元 ep0 的并发 get_state 返回结果不得重新写入已撤销会话
  hub.recordRemoteSnapshot("sess-a", "snap-stale", ep0);
  DSH_CHECK(!hub.isRemoteSnapshotValid("sess-a", "snap-stale"));

  const uint64_t ep1 = hub.remoteSnapshotEpoch();
  hub.recordRemoteSnapshot("sess-a", "snap-2", ep1);
  DSH_CHECK(hub.isRemoteSnapshotValid("sess-a", "snap-2"));
  // blocked_apps 变更同步清扫全部远端快照
  CuaConfig next_cfg = hub.config();
  next_cfg.blocked_apps.push_back("notepad");
  hub.applyConfig(next_cfg);
  DSH_CHECK(!hub.isRemoteSnapshotValid("sess-a", "snap-2"));
}

}  // namespace

int main() {
  dsh::test::initConsoleUtf8();
  DSH_RUN_CASE("First-use notice persistence & subagent guard", testFirstUseNoticePersistenceAndSubagentGuard);
  DSH_RUN_CASE("Deny precedence under allow_all & transitive alias closure", testDenyPrecedenceAllowAllAndTransitiveAliasClosure);
  DSH_RUN_CASE("Delegated child propagation & listSessionDecisions deny-first", testDelegatedChildPropagationAndListDenyFirst);
  DSH_RUN_CASE("System-input approval & 64-bit approval_timeout_ms clamp", testSystemInputApprovalAnd64BitTimeoutClamp);
  DSH_RUN_CASE("Cross-session deny_always & remote snapshot invalidation", testCrossSessionDenyAlwaysAndRemoteSnapInvalidation);
  return dsh::test::finishAndReturn("dsh_cua_consent_state_tests");
}
