#include "common/test_harness.h"

#include "agent/interaction.h"
#include "ui/state/app_controller.h"
#include "ui/state/interaction_gate.h"
#include "ui/views/chat/chat_selection_index.h"
#include "ui/views/settings/models_editor.h"
#include "plugin/host_api_dispatcher.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <functional>
#include <mutex>
#include <stop_token>
#include <string>
#include <thread>
#include <vector>

namespace {

using namespace dsh;
using namespace dsh::ui;

// 严格模拟单 UI 线程事件泵，保证 InteractionGate UI 独占成员零数据竞争且消除轮询抖动
class MockUiQueue {
public:
  void post(std::function<void()> fn) {
    {
      std::scoped_lock lk(mu_);
      q_.push_back(std::move(fn));
    }
    cv_.notify_one();
  }

  bool waitAndDrainOne(std::chrono::milliseconds timeout = std::chrono::milliseconds(1000)) {
    std::function<void()> fn;
    {
      std::unique_lock lk(mu_);
      if (!cv_.wait_for(lk, timeout, [&]() { return !q_.empty(); })) return false;
      fn = std::move(q_.front());
      q_.pop_front();
    }
    if (fn) fn();
    return true;
  }

  void drainAll() {
    while (true) {
      std::function<void()> fn;
      {
        std::scoped_lock lk(mu_);
        if (q_.empty()) break;
        fn = std::move(q_.front());
        q_.pop_front();
      }
      if (fn) fn();
    }
  }

private:
  std::mutex mu_;
  std::condition_variable cv_;
  std::deque<std::function<void()>> q_;
};

agent::UserQuestionItem makeTimedQuestion(int64_t timeout_ms, std::string intent = {}) {
  agent::UserQuestionItem q;
  q.id = "q-timed";
  q.header = "Approval";
  q.question = "Approve access?";
  q.intent_kind = std::move(intent);
  q.blocking_timeout_ms = timeout_ms;
  q.options = {
      {"Allow once", "Once", "allow_once"},
      {"Deny", "Deny", "deny_once"},
  };
  return q;
}

// 1) InteractionGate DeadlineHoldResult：Noop / Held 取消倒计时允许延后回答 / Expired 单次撤回回调
void testInteractionGateDeadlineHoldAndSingleWithdraw() {
  MockUiQueue ui;
  auto gate = std::make_shared<InteractionGate>();
  std::atomic<int> withdraw_count{0};
  gate->bindCallbacks(
      [&](std::function<void()> fn) { ui.post(std::move(fn)); },
      [](std::string_view, std::wstring) {},
      [&](std::string, std::string, std::vector<agent::UserQuestionItem>) {
        withdraw_count.fetch_add(1, std::memory_order_relaxed);
      });

  // 空会话或无待决问答时严格返回 Noop
  DSH_CHECK(gate->holdUserQuestionDeadline("") == InteractionGate::DeadlineHoldResult::Noop);
  DSH_CHECK(gate->holdUserQuestionDeadline("missing-sess") == InteractionGate::DeadlineHoldResult::Noop);

  // 场景 A：超时前调用 holdUserQuestionDeadline -> 返回 Held，超过原倒计时后仍不超时，用户可正常提交
  {
    agent::UserQuestionResponse resp;
    std::thread worker([&]() {
      resp = gate->askQuestions("sess-hold", "c-hold", {makeTimedQuestion(350, "cua-app-approval")}, {});
    });

    DSH_CHECK(ui.waitAndDrainOne());
    DSH_CHECK(gate->pendingUserQuestionFor("sess-hold").has_value());
    DSH_CHECK(gate->holdUserQuestionDeadline("sess-hold") == InteractionGate::DeadlineHoldResult::Held);
    // 重复调用保持幂等 Noop（已锁定倒计时）
    DSH_CHECK(gate->holdUserQuestionDeadline("sess-hold") == InteractionGate::DeadlineHoldResult::Noop);

    // 睡过原 350ms 倒计时，问答仍应保持存活，未触发撤回
    std::this_thread::sleep_for(std::chrono::milliseconds(420));
    ui.drainAll();
    DSH_CHECK(gate->pendingUserQuestionFor("sess-hold").has_value());
    DSH_CHECK(withdraw_count.load() == 0);

    gate->resolveUserQuestion(false, {{"Allow once"}}, "sess-hold");
    worker.join();
    ui.drainAll();
    DSH_CHECK(!resp.cancelled && !resp.timed_out && resp.dismissed_by_user);
    DSH_CHECK(resp.answers.size() == 1 && resp.answers[0].size() == 1 && resp.answers[0][0] == "Allow once");
  }

  // 场景 B：CUA 专属卡片自然超时 -> timed_out=true 且不触发普通澄清草稿回灌回调
  {
    agent::UserQuestionResponse resp;
    std::thread worker([&]() {
      resp = gate->askQuestions("sess-cua-exp", "c-cua-exp", {makeTimedQuestion(70, "cua-app-approval")}, {});
    });
    DSH_CHECK(ui.waitAndDrainOne());
    worker.join();
    ui.drainAll();
    DSH_CHECK(resp.cancelled && resp.timed_out && !resp.dismissed_by_user);
    DSH_CHECK(withdraw_count.load() == 0);
    DSH_CHECK(!gate->pendingUserQuestionFor("sess-cua-exp").has_value());
  }

  // 场景 C：普通澄清提问自然超时 -> timed_out=true 且 on_question_withdrawn 精确触发一次
  {
    agent::UserQuestionResponse resp;
    std::thread worker([&]() {
      resp = gate->askQuestions("sess-exp", "c-exp", {makeTimedQuestion(250)}, {});
    });
    DSH_CHECK(ui.waitAndDrainOne());
    DSH_CHECK(gate->pendingUserQuestionFor("sess-exp").has_value());
    worker.join();
    ui.drainAll();
    DSH_CHECK(resp.cancelled && resp.timed_out && !resp.dismissed_by_user);
    DSH_CHECK(withdraw_count.load() == 1);
    DSH_CHECK(!gate->pendingUserQuestionFor("sess-exp").has_value());
  }

  // 场景 D：工作线程已超时撤出 wait、UI 清理回调尚未执行时调用 holdUserQuestionDeadline -> 返回 Expired 且仅触发一次撤回回调
  {
    withdraw_count.store(0);
    agent::UserQuestionResponse resp;
    std::thread worker([&]() {
      resp = gate->askQuestions("sess-hold-exp", "c-hold-exp", {makeTimedQuestion(180)}, {});
    });
    DSH_CHECK(ui.waitAndDrainOne());
    DSH_CHECK(gate->pendingUserQuestionFor("sess-hold-exp").has_value());
    // 等工作线程先超时退出并把清理任务压入 UI 队列，但不排空队列，精准复现竞态窗口
    worker.join();
    DSH_CHECK(resp.cancelled && resp.timed_out);
    DSH_CHECK(gate->holdUserQuestionDeadline("sess-hold-exp") == InteractionGate::DeadlineHoldResult::Expired);
    DSH_CHECK(withdraw_count.load() == 1);
    DSH_CHECK(!gate->pendingUserQuestionFor("sess-hold-exp").has_value());
    // 排空迟到的工作线程清理回调不得重复触发撤回通知
    ui.drainAll();
    DSH_CHECK(withdraw_count.load() == 1);
  }

  // 场景 E：工作线程已超时撤出 wait、UI 清理回调尚未执行时调用 resolveUserQuestion -> 仍保全用户草稿且单次撤回
  {
    withdraw_count.store(0);
    agent::UserQuestionResponse resp;
    std::thread worker([&]() {
      resp = gate->askQuestions("sess-submit-race", "c-submit-race", {makeTimedQuestion(180)}, {});
    });
    DSH_CHECK(ui.waitAndDrainOne());
    DSH_CHECK(gate->pendingUserQuestionFor("sess-submit-race").has_value());
    worker.join();
    DSH_CHECK(resp.cancelled && resp.timed_out);
    gate->resolveUserQuestion(false, {{"Late answer"}}, "sess-submit-race");
    DSH_CHECK(withdraw_count.load() == 1);
    DSH_CHECK(!gate->pendingUserQuestionFor("sess-submit-race").has_value());
    ui.drainAll();
    DSH_CHECK(withdraw_count.load() == 1);
  }

  // 场景 F：外部 stop_token 取消提问 -> cancelled=true, timed_out=false, 触发单次草稿保全
  {
    withdraw_count.store(0);
    std::stop_source ss;
    agent::UserQuestionResponse resp;
    std::thread worker([&]() {
      resp = gate->askQuestions("sess-cancel", "c-cancel", {makeTimedQuestion(5000)}, ss.get_token());
    });
    DSH_CHECK(ui.waitAndDrainOne());
    DSH_CHECK(gate->pendingUserQuestionFor("sess-cancel").has_value());
    ss.request_stop();
    worker.join();
    ui.drainAll();
    DSH_CHECK(resp.cancelled && !resp.timed_out && !resp.dismissed_by_user);
    DSH_CHECK(withdraw_count.load() == 1);
    DSH_CHECK(!gate->pendingUserQuestionFor("sess-cancel").has_value());
  }

  gate->shutdown();
  ui.drainAll();
}

// 1b) InteractionGate requestApproval：批准、拒绝、只读工具会话内始终放行 vs 写/终端工具禁止始终放行、以及 stop_token 取消
void testInteractionGateToolApproval() {
  MockUiQueue ui;
  auto gate = std::make_shared<InteractionGate>();
  gate->bindCallbacks([&](std::function<void()> fn) { ui.post(std::move(fn)); },
                      [](std::string_view, std::wstring) {}, nullptr);

  auto makePre = [](std::string sid, std::string cid, std::string tool, std::string raw_args,
                    bool is_mutating, std::stop_token stop = {}) {
    agent::ToolPreExecuteContext pre;
    pre.session_id = std::move(sid);
    pre.call_id = std::move(cid);
    pre.tool_name = std::move(tool);
    pre.raw_arguments = std::move(raw_args);
    pre.is_mutating = is_mutating;
    pre.stop = stop;
    return pre;
  };

  // 只读工具批准并勾选 always_allow：同一会话第二次直接免弹窗通过
  {
    bool ok1 = false;
    std::string deny1;
    std::thread w1([&]() {
      ok1 = gate->requestApproval(makePre("sess-ap", "c1", "read_file", R"({"path":"a.txt"})", false), deny1, {});
    });
    DSH_CHECK(ui.waitAndDrainOne());
    DSH_CHECK(gate->pendingApprovalFor("sess-ap").has_value());
    gate->resolveApproval(true, {}, /*always_allow=*/true, "sess-ap");
    w1.join();
    DSH_CHECK(ok1);

    std::string deny2;
    const bool ok2 = gate->requestApproval(makePre("sess-ap", "c2", "read_file", R"({"path":"b.txt"})", false), deny2, {});
    DSH_CHECK(ok2);
  }

  // 变更工具（is_mutating=true）即使勾选 always_allow 也不得持久放行，第二次仍需审批；同时验证拒绝原因透传
  {
    bool ok1 = false;
    std::string deny1;
    std::thread w1([&]() {
      ok1 = gate->requestApproval(makePre("sess-ap", "c3", "write_file", R"({"path":"a.txt"})", true), deny1, {});
    });
    DSH_CHECK(ui.waitAndDrainOne());
    gate->resolveApproval(true, {}, /*always_allow=*/true, "sess-ap");
    w1.join();
    DSH_CHECK(ok1);

    bool ok2 = true;
    std::string deny2;
    std::thread w2([&]() {
      ok2 = gate->requestApproval(makePre("sess-ap", "c4", "write_file", R"({"path":"b.txt"})", true), deny2, {});
    });
    DSH_CHECK(ui.waitAndDrainOne());
    DSH_CHECK(gate->pendingApprovalFor("sess-ap").has_value());
    gate->resolveApproval(false, "User declined write", false, "sess-ap");
    w2.join();
    DSH_CHECK(!ok2 && deny2 == "User declined write");
  }

  // stop_token 取消阻塞审批立即唤醒并返回拒绝
  {
    std::stop_source ss;
    bool ok = true;
    std::string deny;
    std::thread w([&]() {
      ok = gate->requestApproval(makePre("sess-ap-stop", "c5", "bash", R"({"cmd":"echo hi"})", true, ss.get_token()),
                                 deny, {});
    });
    DSH_CHECK(ui.waitAndDrainOne());
    ss.request_stop();
    w.join();
    ui.drainAll();
    DSH_CHECK(!ok && !deny.empty());
    DSH_CHECK(!gate->pendingApprovalFor("sess-ap-stop").has_value());
  }

  gate->shutdown();
  ui.drainAll();
}

// 2) CUA 首次使用引导鉴别谓词严格防伪造（isCuaFirstUseQuestionItem）
void testCuaFirstUseQuestionPredicate() {
  agent::UserQuestionItem valid;
  valid.id = std::string(agent::kCuaFirstUseQuestionId);
  valid.question = std::string(agent::kCuaFirstUseQuestion);
  valid.detail = std::string(agent::kCuaFirstUseDetail);
  valid.options = {{std::string(agent::kCuaFirstUseAck), "", "ack"}};
  DSH_CHECK(agent::isCuaFirstUseQuestionItem(valid));

  auto forged_intent = valid;
  forged_intent.intent_kind = "cua-app-approval";
  DSH_CHECK(!agent::isCuaFirstUseQuestionItem(forged_intent));

  auto forged_detail = valid;
  forged_detail.detail = "Custom spoofed detail";
  DSH_CHECK(!agent::isCuaFirstUseQuestionItem(forged_detail));

  auto forged_multi = valid;
  forged_multi.multi_select = true;
  DSH_CHECK(!agent::isCuaFirstUseQuestionItem(forged_multi));
}

// 3) 模型编辑器重试策略草稿校验（normal / always / off / inherited 与退避上下界检查）
void testModelEditorRetryPolicyDraftValidation() {
  // 继承默认（空模式）
  {
    ProviderEditorDraft d;
    d.retry_mode = L"";
    compat::RetryPolicyConfig out;
    auto v = evaluateRetryPolicyDraft(d, true, &out);
    DSH_CHECK(v.ok && out.isInherited());
  }

  // off 模式合法且正确输出
  {
    ProviderEditorDraft d;
    d.retry_mode = L"off";
    compat::RetryPolicyConfig out;
    auto v = evaluateRetryPolicyDraft(d, true, &out);
    DSH_CHECK(v.ok && out.mode == "off");
  }

  // normal 合法完整参数 + 退避校验
  {
    ProviderEditorDraft d;
    d.retry_mode = L"normal";
    d.retry_max_retries_text = L"4";
    d.retry_initial_delay_text = L"500";
    d.retry_max_delay_text = L"8000";
    d.retry_jitter_text = L"0.15";
    d.retry_codes_customized = true;
    d.retry_selected_codes = {"RATE_LIMIT", "SERVER"};
    compat::RetryPolicyConfig out;
    auto v = evaluateRetryPolicyDraft(d, true, &out);
    DSH_CHECK(v.ok && out.mode == "normal");
    DSH_CHECK(out.max_retries.value_or(-1) == 4);
    DSH_CHECK(out.initial_delay_ms.value_or(-1) == 500);
    DSH_CHECK(out.max_delay_ms.value_or(-1) == 8000);
    DSH_CHECK(out.retryable_codes.size() == 2);
  }

  // 初始退避大于最大退避必须报错
  {
    ProviderEditorDraft d;
    d.retry_mode = L"normal";
    d.retry_max_retries_text = L"3";
    d.retry_initial_delay_text = L"5000";
    d.retry_max_delay_text = L"1000";
    auto v = evaluateRetryPolicyDraft(d, true, nullptr);
    DSH_CHECK(!v.ok && !v.message.empty());
  }

  // 超过 32 位有符号整型上限的退避毫秒/重试次数必须被拒绝，杜绝溢出回绕
  {
    ProviderEditorDraft d;
    d.retry_mode = L"normal";
    d.retry_initial_delay_text = L"3000000000";
    auto v = evaluateRetryPolicyDraft(d, true, nullptr);
    DSH_CHECK(!v.ok && v.field == "initialDelayMs");
  }
  {
    ProviderEditorDraft d;
    d.retry_mode = L"normal";
    d.retry_max_retries_text = L"3000000000";
    auto v = evaluateRetryPolicyDraft(d, true, nullptr);
    DSH_CHECK(!v.ok && v.field == "maxRetries");
  }
  // 未知重试模式必须被拒绝；off 模式忽略退避字段校验与写入
  {
    ProviderEditorDraft d;
    d.retry_mode = L"bogus";
    auto v = evaluateRetryPolicyDraft(d, true, nullptr);
    DSH_CHECK(!v.ok && v.field == "mode");
  }
  {
    ProviderEditorDraft d;
    d.retry_mode = L"off";
    d.retry_initial_delay_text = L"not-a-number";
    compat::RetryPolicyConfig out;
    auto v = evaluateRetryPolicyDraft(d, true, &out);
    DSH_CHECK(v.ok && out.mode == "off" && !out.initial_delay_ms.has_value());
  }
}

void testChatMarkdownSelectionRouting() {
  using namespace dsh::ui;
  clearChatMarkdownSelection();
  ChatMarkdownSelectionSite site;
  site.key = L"assistant:1";
  site.kind = QuoteSourceKind::AssistantProse;
  site.turn_key = L"1";
  site.message_id = site.key;
  site.settled = true;
  site.raw_markdown = L"some **bold** text";
  setChatMarkdownSelection(site, L"bold", el::Rect{10.f, 20.f, 30.f, 15.f});
  auto candidate = resolveChatQuoteCandidate(el::TextSelectionInfo{});
  DSH_CHECK(candidate.valid && candidate.has_settled_content);
  DSH_CHECK(candidate.markdown == L"**bold**");
  DSH_CHECK(candidate.bounds.x == 10.f && candidate.bounds.w == 30.f);
  site.key = L"streaming:assistant";
  site.streaming = true;
  site.settled = false;
  setChatMarkdownSelection(site, L"bold", el::Rect{});
  candidate = resolveChatQuoteCandidate(el::TextSelectionInfo{});
  DSH_CHECK(!candidate.valid);
  clearChatMarkdownSelection();

  // 整块选区：whole_block=true 直接按 [source_start, source_end) 切出源 Markdown 围栏，不走平铺文本反推
  site.key = L"assistant:block";
  site.kind = QuoteSourceKind::AssistantProse;
  site.streaming = false;
  site.settled = true;
  site.raw_markdown = L"引言段\n\n```ts\nconst x = 1;\n```\n\n收尾段";
  const size_t s0 = site.raw_markdown.find(L"```ts");
  const size_t s1 = site.raw_markdown.find(L"```", s0 + 3) + 3;
  setChatMarkdownSelection(site, L"const x = 1;", el::Rect{1.f, 2.f, 30.f, 40.f}, true, s0, s1);
  candidate = resolveChatQuoteCandidate(el::TextSelectionInfo{});
  DSH_CHECK(candidate.valid && candidate.markdown == L"```ts\nconst x = 1;\n```");
  setChatMarkdownSelection(site, L"const x = 1;", el::Rect{}, true, s0, site.raw_markdown.size() + 10);
  candidate = resolveChatQuoteCandidate(el::TextSelectionInfo{});
  DSH_CHECK(!candidate.valid);
  clearChatMarkdownSelection();

  // RichText 站点：纯文本用户气泡引用，且与 Markdown 选区状态互斥同步失效
  ChatRichTextSelectionSite rsite;
  rsite.key = L"user-richtext:7";
  rsite.kind = QuoteSourceKind::UserBubble;
  rsite.turn_key = L"1";
  rsite.message_id = rsite.key;
  setChatRichTextSelection(rsite, L"> 用户 > 引用与 [已隐藏]", el::Rect{5.f, 6.f, 40.f, 16.f});
  DSH_CHECK(!chatMarkdownSelectionState().active);
  candidate = resolveChatQuoteCandidate(el::TextSelectionInfo{});
  DSH_CHECK(candidate.valid && candidate.markdown == L"> 用户 > 引用与 [已隐藏]");
  setChatMarkdownSelection(site, L"bold", el::Rect{10.f, 20.f, 30.f, 15.f});
  DSH_CHECK(!chatRichTextSelectionState().active);
  clearChatMarkdownSelection();
  clearChatRichTextSelection();
}

void testQuoteChipPreservesLongMarkdown() {
  // 引用胶囊内容保留完整 Markdown，仅标签按首行截断显示。
  dsh::test::ScopedTempDir tmp("dsh_quote_chip_");
  auto ctrl = std::make_shared<dsh::ui::AppController>(tmp.path);
  std::wstring long_text = L"> ";
  long_text += std::wstring(700, L'长');
  ctrl->quoteTextToComposer(long_text);
  const auto& chip = ctrl->pendingQuoteChip();
  DSH_CHECK(chip.has_value());
  if (chip) {
    DSH_CHECK(chip->content == long_text);
    DSH_CHECK(chip->label.size() == 73);
    DSH_CHECK(chip->label.back() == L'…');
  }
  ctrl->shutdown();
}

}  // namespace

void testAppControllerRejectsUnopenableWorkspaceRegistry() {
  // 损坏的 workspace.json 使 Registry::open 失败；UI 入口必须拿到显式错误并拒绝启动，不能空快照+回退 cwd 分组。
  dsh::test::ScopedTempDir tmp("dsh_ws_startup_reject_");
  tmp.writeText("storages/workspace.json", "{not-valid-json");
  auto ctrl = std::make_shared<dsh::ui::AppController>(tmp.path);
  DSH_CHECK(!ctrl->workspaceRegistryError().empty());
  DSH_CHECK(ctrl->knownWorkspaces().empty() && ctrl->sessions().empty());
  ctrl->startInitialLoad();
  DSH_CHECK(ctrl->isLoadingSessions());  // 启动被拒绝，不会 finalize 成“有效空工作区”界面
  DSH_CHECK(ctrl->sessions().empty() && ctrl->knownWorkspaces().empty());
  auto added = ctrl->addWorkspaceFolderChecked(dsh::utf::wideToUtf8(tmp.path.wstring()));
  DSH_CHECK(!added.ok() && added.error().code == "WORKSPACE_REGISTRY_NOT_OPENED");  // 写入服务同被拒绝
  ctrl->shutdown();
}

void testOpenSettingsByIdRoutesSections() {
  dsh::test::ScopedTempDir tmp("dsh_settings_by_id_");
  auto ctrl = std::make_shared<dsh::ui::AppController>(tmp.path);

  // 未知 id 与缺省行为：打开设置并落在默认分区（通用设置）。
  ctrl->setSettingsOpen(false);
  ctrl->openSettingsById("no-such-section");
  DSH_CHECK(ctrl->isSettingsOpen());
  DSH_CHECK(ctrl->activeSettingsSection() == dsh::ui::SettingsSection::General);

  // 内置分区 id：语音反馈 api-key-invalid 迁移后的目标 models 可直接按 id 打开。
  ctrl->openSettingsById("models");
  DSH_CHECK(ctrl->activeSettingsSection() == dsh::ui::SettingsSection::Models);
  ctrl->openSettingsById("account");
  DSH_CHECK(ctrl->activeSettingsSection() == dsh::ui::SettingsSection::Account);

  // 注册 settings.section 插件分区后按 id 打开；卸载后导航移除并回退默认分区。
  dsh::plugin::HostApiDispatcher::Context ctx;
  ctx.plugin_id = "acme";
  ctx.capabilities = {"ui_contributions"};
  const auto reg = dsh::plugin::HostApiDispatcher::registerSlot(
      ctx, nlohmann::json{{"name", "settings.section"}, {"id", "acme"}, {"titleZh", "Acme 设置"},
                          {"titleEn", "Acme settings"}, {"component", "acme.js"}});
  const uint64_t registration = reg.value("id", uint64_t{0});
  DSH_CHECK(registration != 0);

  ctrl->openSettingsById("acme");
  DSH_CHECK(ctrl->activeSettingsSection() == dsh::ui::SettingsSection::PluginSettings);
  DSH_CHECK(ctrl->activePluginSettingsSection() == "acme");

  bool listed = false;
  for (const auto& entry : ctrl->uiPluginHost().settingsSectionEntries()) {
    if (entry.id == "acme") listed = true;
  }
  DSH_CHECK(listed);

  dsh::plugin::HostApiDispatcher::unregisterSlot(ctx, registration);
  listed = false;
  for (const auto& entry : ctrl->uiPluginHost().settingsSectionEntries()) {
    if (entry.id == "acme") listed = true;
  }
  DSH_CHECK(!listed);
  ctrl->openSettingsById("acme");
  DSH_CHECK(ctrl->activeSettingsSection() == dsh::ui::SettingsSection::General);
  ctrl->shutdown();
}

int main() {
  dsh::test::initConsoleUtf8();
  DSH_RUN_CASE("AppController rejects startup on unopenable WorkspaceRegistry", testAppControllerRejectsUnopenableWorkspaceRegistry);
  DSH_RUN_CASE("AppController keeps full Markdown in quote chip", testQuoteChipPreservesLongMarkdown);
  DSH_RUN_CASE("Chat quote routing accepts settled Markdown and rejects streaming", testChatMarkdownSelectionRouting);
  DSH_RUN_CASE("InteractionGate DeadlineHoldResult & single withdraw",
               testInteractionGateDeadlineHoldAndSingleWithdraw);
  DSH_RUN_CASE("InteractionGate requestApproval & always-allow guards",
               testInteractionGateToolApproval);
  DSH_RUN_CASE("isCuaFirstUseQuestionItem anti-spoofing predicate",
               testCuaFirstUseQuestionPredicate);
  DSH_RUN_CASE("Models editor retry policy draft validation",
               testModelEditorRetryPolicyDraftValidation);
  DSH_RUN_CASE("openSettingsById selects builtin/plugin sections and falls back for unknown ids",
               testOpenSettingsByIdRoutesSections);
  return dsh::test::finishAndReturn("dsh_interaction_gate_tests");
}
