#include "plugin/builtins/subagent_mount.h"

#include "agent/multi/async_agents.h"
#include "agent/multi/subagent.h"
#include "agent/multi/team_service.h"
#include "agent/preset_registry.h"
#include "agent/surface.h"
#include "base/crypto.h"
#include "base/utf.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <mutex>
#include <sstream>
#include "plugin/builtins/agent_team_tools_internal.h"

namespace dsh::plugin::agent_team_detail {

namespace {

class WaitAgentTool final : public agent::ITool {
public:
  explicit WaitAgentTool(std::shared_ptr<agent::SessionManager> smgr) : smgr_(std::move(smgr)) {}
  llm::ToolSchema schema() const override {
    return {
        "wait_agent",
        "Wait for input at your next step: agent messages, subagent completion notices, and user steering. Call this instead of polling or sleeping when only pending subagent results remain. Returns immediately if unreported input is already waiting; otherwise blocks until input arrives or the timeout elapses. To end your turn instead, simply finish without calling this tool; the next result starts a new turn. timeout_ms defaults to 30000 and must be an integer from 10000 through 3600000.",
        {{"type", "object"},
         {"properties", {
             {"timeout_ms", {{"type", "integer"},
                             {"description", "Maximum time to wait in milliseconds, from 10000 through 3600000. Defaults to 30000."}}},
         }},
         {"required", nlohmann::json::array()}},
    };
  }
  nlohmann::json outputSchema() const override {
    return {
        {"type", "object"},
        {"additionalProperties", false},
        {"properties", {
            {"timedOut", {{"type", "boolean"}}},
        }},
        {"required", nlohmann::json::array({"timedOut"})},
    };
  }
  int64_t defaultTimeoutMs() const noexcept override { return 3'600'000; }
  bool isEnabled(const agent::ToolActivationContext&) const noexcept override { return true; }
  agent::ToolResult execute(const nlohmann::json& args, const agent::ToolExecutionContext& ctx) override {
    constexpr int64_t kDefaultTimeoutMs = 30'000;
    constexpr int64_t kMinTimeoutMs = 10'000;
    constexpr int64_t kMaxTimeoutMs = 3'600'000;
    int64_t timeout_ms = kDefaultTimeoutMs;
    if (args.contains("timeout_ms") && !args["timeout_ms"].is_null()) {
      if (!args["timeout_ms"].is_number_integer()) {
        return {"WAIT_INVALID_TIMEOUT: timeout_ms must be an integer from 10000 through 3600000", true};
      }
      timeout_ms = args["timeout_ms"].get<int64_t>();
      if (timeout_ms < kMinTimeoutMs || timeout_ms > kMaxTimeoutMs) {
        return {"WAIT_INVALID_TIMEOUT: timeout_ms must be an integer from 10000 through 3600000", true};
      }
    }
    auto smgr = smgr_.lock();
    auto loop = smgr ? smgr->findLiveSession(ctx.session_id) : nullptr;
    if (!loop) return {"WAIT_UNAVAILABLE: wait_agent requires a live calling agent", true};

    // 上游以 rootCallId 去重：同一外层 PTC 调用内已报告过的挂起输入不再结束后续等待
    const std::string root_key = (ctx.parent.has_value() && !ctx.parent->token.empty())
                                     ? ctx.parent->token
                                     : (ctx.call_id.empty() ? std::string("call") : ctx.call_id);
    auto fresh_pending = [&]() {
      std::vector<std::string> fresh;
      const auto pending = loop->pendingNextStepMessageIds();
      std::scoped_lock lk(report_mu_);
      auto& rec = reported_[ctx.session_id];
      if (rec.root_key != root_key) {
        rec.root_key = root_key;
        rec.ids.clear();
      }
      for (const auto& id : pending) {
        if (!rec.ids.contains(id)) fresh.push_back(id);
      }
      if (!fresh.empty()) {
        for (const auto& id : pending) rec.ids.insert(id);
      }
      return fresh;
    };
    auto finish = [&](bool timed_out) {
      agent::ToolResult tr{timed_out ? "{\"timedOut\":true}" : "{\"timedOut\":false}", false};
      if (ctx.for_program) tr.program_value = nlohmann::json{{"timedOut", timed_out}};
      return tr;
    };

    if (!fresh_pending().empty()) return finish(false);
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    // 回调可能被 AgentLoop 复制后在退订之后才执行；等待状态必须用 shared_ptr，不能捕获栈引用。
    struct WaitState {
      std::mutex mu;
      std::condition_variable cv;
      uint64_t version = 0;
    };
    auto wait_state = std::make_shared<WaitState>();
    auto nudge = [wait_state]() {
      {
        std::scoped_lock lk(wait_state->mu);
        ++wait_state->version;
      }
      wait_state->cv.notify_all();
    };
    const uint64_t sub_id = loop->subscribeInboxSignal(nudge);
    struct UnsubscribeGuard {
      std::shared_ptr<agent::AgentLoop> loop;
      uint64_t id = 0;
      ~UnsubscribeGuard() {
        if (loop) loop->unsubscribeInboxSignal(id);
      }
    } unsub_guard{loop, sub_id};
    std::stop_callback cancel_cb(ctx.stop, nudge);
    while (true) {
      if (ctx.stop.stop_requested()) return {"wait_agent cancelled", true};
      if (!fresh_pending().empty()) return finish(false);
      if (std::chrono::steady_clock::now() >= deadline) return finish(true);
      std::unique_lock lk(wait_state->mu);
      const uint64_t seen = wait_state->version;
      // 持锁复查，避免入队通知恰在检查与进入等待之间丢失
      if (!fresh_pending().empty()) return finish(false);
      wait_state->cv.wait_until(lk, deadline, [&]() {
        return wait_state->version != seen || ctx.stop.stop_requested();
      });
    }
  }

private:
  struct Reported {
    std::string root_key;
    std::unordered_set<std::string> ids;
  };
  std::weak_ptr<agent::SessionManager> smgr_;
  mutable std::mutex report_mu_;
  mutable std::unordered_map<std::string, Reported> reported_;
};

class SendAgentMessageTool final : public agent::ITool {
public:
  SendAgentMessageTool(std::shared_ptr<agent::SessionManager> smgr,
                       std::shared_ptr<agent::AsyncAgentRegistry> reg,
                       std::shared_ptr<SubagentLiveState> state)
      : smgr_(std::move(smgr)), reg_(std::move(reg)), state_(std::move(state)) {}
  llm::ToolSchema schema() const override {
    return {
        "send_message",
        "Send a message to an agent. A working agent receives it at its next step; an idle agent starts a new turn with it. Returns delivery confirmation.",
        {{"type", "object"},
         {"properties", {
             {"agent", {{"type", "string"}, {"description", "The name of another agent in your subagent tree, as shown by list_agents."}}},
             {"message", {{"type", "string"}, {"description", "The message to deliver to the agent."}}},
         }},
         {"required", nlohmann::json::array({"agent", "message"})}},
    };
  }
  nlohmann::json outputSchema() const override {
    return {
        {"type", "object"},
        {"additionalProperties", false},
        {"properties", {
            {"messageId", {{"type", "string"}}},
        }},
        {"required", nlohmann::json::array({"messageId"})},
    };
  }
  bool isEnabled(const agent::ToolActivationContext&) const noexcept override { return true; }
  agent::ToolResult execute(const nlohmann::json& args, const agent::ToolExecutionContext& ctx) override {
    const std::string aid = args.value("agent", std::string{});
    const std::string msg = args.value("message", std::string{});
    if (aid.empty() || msg.empty()) return {"Both 'agent' and 'message' must be non-empty", true};

    auto smgr = smgr_.lock();
    if (!smgr || !reg_) return {"SessionManager unavailable", true};
    auto sender = smgr->findLiveSession(ctx.session_id);
    if (!sender) return {"SENDER_NOT_LIVE: send_message requires a live calling agent", true};
    std::string root_id = smgr->resolveRootSessionId(ctx.session_id);
    if (root_id.empty()) root_id = ctx.session_id;
    const std::string sender_name = reg_->memberNameOf(root_id, ctx.session_id);
    const nlohmann::json source = {
        {"kind", "agent-message"}, {"form", "relay"}, {"senderSessionId", ctx.session_id}};
    const std::string text = "Agent " + sender_name + " sent a message: " + msg;

    if (aid == "lead") {
      if (root_id == ctx.session_id) {
        return {"CANNOT_MESSAGE_SELF: Current session is already lead", true};
      }
      auto lead = smgr->findLiveSession(root_id);
      if (!lead) return {"LEAD_NOT_LIVE: Root lead session is not attached", true};
      std::string message_id;
      if (lead->status() == agent::AgentStatus::Running) {
        message_id = lead->enqueueMessageWithSource(text, source, agent::InboxTarget::Steering);
      } else if (auto driver = smgr->wakeupDriver()) {
        auto wr = driver->wakeSession(root_id, text, source, agent::InboxTarget::Steering);
        if (!wr) return {wr.error().message, true};
        message_id = wr.value().message_id;
      } else {
        message_id = lead->enqueueMessageWithSource(text, source, agent::InboxTarget::Steering);
      }
      // 只有发给直接父代理才可能省略子代理的 closing text；顶层与 PTC 嵌套同样登记，
      // 之后若还有任何顶层/PTC 嵌套工具调用由注册表按事件顺序撤销省略。
      if (sender->sessionHeader().parent_session.has_value() &&
          *sender->sessionHeader().parent_session == root_id) {
        reg_->markSentToParent(ctx.session_id, ctx.call_id);
      }
      agent::ToolResult tr{"message delivered to agent lead (messageId: " + message_id + ")", false,
                           nlohmann::json{{"messageId", message_id}, {"agent", "lead"}}};
      if (ctx.for_program) tr.program_value = nlohmann::json{{"messageId", message_id}};
      return tr;
    }

    // 限定仅允许向同一根会话树内的子智能体发送消息；按名称解析后投递并立即返回 messageId
    auto member = reg_->resolveMemberInTree(root_id, aid);
    if (!member) return {member.error().code + ": " + member.error().message, true};
    if (!member.value().first.empty() && member.value().first == ctx.session_id) {
      return {"CANNOT_MESSAGE_SELF: Cannot send_message to current session", true};
    }
    auto res = reg_->sendMessage(member.value().first, msg, sender, ctx.stop, state_ ? state_->maxActive() : 8);
    if (!res) return {res.error().message, true};
    const std::string message_id = res.value();
    // 任何非根层的直接父代理（不只是根 lead）收到最后消息时，都应省略重复 closing text。
    if (sender->sessionHeader().parent_session.has_value() &&
        *sender->sessionHeader().parent_session == member.value().first) {
      reg_->markSentToParent(ctx.session_id, ctx.call_id);
    }
    agent::ToolResult tr{"message delivered to agent " + aid + " (messageId: " + message_id + ")", false,
                         nlohmann::json{{"messageId", message_id}, {"agent", aid}}};
    if (ctx.for_program) tr.program_value = nlohmann::json{{"messageId", message_id}};
    return tr;
  }

private:
  std::weak_ptr<agent::SessionManager> smgr_;
  std::shared_ptr<agent::AsyncAgentRegistry> reg_;
  std::shared_ptr<SubagentLiveState> state_;
};

class InterruptAgentTool final : public agent::ITool {
public:
  InterruptAgentTool(std::shared_ptr<agent::SessionManager> smgr,
                     std::shared_ptr<agent::AsyncAgentRegistry> reg,
                     std::shared_ptr<SubagentLiveState> state)
      : smgr_(std::move(smgr)), reg_(std::move(reg)), state_(std::move(state)) {}
  llm::ToolSchema schema() const override {
    return {
        "interrupt_agent",
        "Interrupt one running agent in the current session tree, such as a background subagent that is no longer needed. Stops only the target's current turn; it remains resumable with send_message. Descendant agents are not interrupted. Returns once cancellation is requested; does not wait for the target to stop.",
        {{"type", "object"},
         {"properties", {
             {"agent", {{"type", "string"},
                         {"description", "The name of the agent to interrupt, as shown by list_agents."}}},
         }},
         {"required", nlohmann::json::array({"agent"})}},
    };
  }
  nlohmann::json outputSchema() const override {
    return {
        {"type", "object"},
        {"additionalProperties", false},
        {"properties", {
            {"accepted", {{"type", "boolean"}}},
        }},
        {"required", nlohmann::json::array({"accepted"})},
    };
  }
  bool isMutating() const noexcept override { return true; }
  bool isEnabled(const agent::ToolActivationContext&) const noexcept override { return true; }
  agent::ToolResult execute(const nlohmann::json& args, const agent::ToolExecutionContext& ctx) override {
    const std::string aid = args.value("agent", std::string{});
    if (aid.empty()) return {"Missing target 'agent'", true};

    std::string target_slot_id;
    if (auto smgr = smgr_.lock(); smgr && !ctx.session_id.empty()) {
      std::string root_id = smgr->resolveRootSessionId(ctx.session_id);
      if (root_id.empty()) root_id = ctx.session_id;
      if (aid == "lead") {
        // 根代理不是任何子代理激活；子代理调用这项是已接受的无操作，与上游 manager.interrupt 对无激活目标一致
        if (root_id == ctx.session_id) return {"CANNOT_INTERRUPT_SELF: Cannot interrupt current session", true};
        agent::ToolResult tr{"interrupt requested for agent lead", false, nlohmann::json{{"accepted", true}}};
        if (ctx.for_program) tr.program_value = nlohmann::json{{"accepted", true}};
        return tr;
      }
      const auto tree = reg_->listTreeForRoot(root_id);
      bool matched = false;
      for (const auto& m : tree) {
        if (m.agent_id == aid || m.name == aid || m.full_path == aid ||
            (!m.child_session_id.empty() && m.child_session_id == aid)) {
          if (!m.child_session_id.empty() && m.child_session_id == ctx.session_id) {
            return {"CANNOT_INTERRUPT_SELF: Cannot interrupt current session", true};
          }
          target_slot_id = m.agent_id;
          matched = true;
          break;
        }
      }
      if (!matched) {
        return {"SUBAGENT_OUT_OF_LINEAGE: Target subagent '" + aid +
                    "' does not belong to the current session tree",
                true};
      }
    }

    if (target_slot_id.empty()) target_slot_id = aid;
    auto res = reg_->interruptAgent(target_slot_id);
    if (!res) return {res.error().message, true};
    // 上游 interrupt 只请求取消并立即返回；不等待子代理退出、不 join worker
    agent::ToolResult tr{"interrupt requested for agent " + aid, false, nlohmann::json{{"accepted", true}}};
    if (ctx.for_program) {
      tr.program_value = nlohmann::json{{"accepted", true}};
    }
    return tr;
  }

private:
  std::weak_ptr<agent::SessionManager> smgr_;
  std::shared_ptr<agent::AsyncAgentRegistry> reg_;
  std::shared_ptr<SubagentLiveState> state_;
};

}  // namespace

void registerAgentMessagingTools(PluginContext& ctx,
                                std::shared_ptr<agent::SessionManager> smgr,
                                std::shared_ptr<agent::AsyncAgentRegistry> reg,
                                std::shared_ptr<SubagentLiveState> state) {
  ctx.registerTool(std::make_shared<WaitAgentTool>(smgr));
  ctx.registerTool(std::make_shared<SendAgentMessageTool>(smgr, reg, state));
  ctx.registerTool(std::make_shared<InterruptAgentTool>(smgr, reg, state));
}

}  // namespace dsh::plugin::agent_team_detail
