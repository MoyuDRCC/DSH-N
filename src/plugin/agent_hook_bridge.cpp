#include "plugin/agent_hook_bridge.h"

#include "agent/agent_hooks.h"
#include "agent/tool.h"
#include "base/log.h"

#include <algorithm>
#include <unordered_set>

namespace dsh::plugin {
namespace {

struct BreakerState {
  std::string plugin_id;
  std::shared_ptr<IExternalPluginRuntime> runtime;
  std::shared_ptr<ServiceRegistry> services;
  std::stop_token plugin_stop;
  std::atomic<int> consecutive_failures{0};
  std::atomic<bool> tripped{false};

  // 执行一次带超时与连续失败熔断保护的钩子调用
  std::optional<nlohmann::json> invokeSafe(std::string_view hook_name,
                                           const nlohmann::json& payload,
                                           std::stop_token call_stop) {
    if (!runtime || tripped.load(std::memory_order_acquire)) return std::nullopt;

    std::stop_source combined;
    std::stop_callback cb1(plugin_stop, [&combined]() { combined.request_stop(); });
    std::stop_callback cb2(call_stop, [&combined]() { combined.request_stop(); });

    auto res = runtime->invokeHook(hook_name, payload, combined.get_token(), AgentHookBridge::kHookTimeoutMs);
    if (!res) {
      // 若调用因用户主动取消，不计入插件异常熔断计数
      if (call_stop.stop_requested() || plugin_stop.stop_requested()) return std::nullopt;
      const int fails = consecutive_failures.fetch_add(1, std::memory_order_acq_rel) + 1;
      DSH_LOG_WARN("plugin",
                   "Agent hook '" + std::string(hook_name) + "' failed for plugin '" + plugin_id + "' (" +
                       std::to_string(fails) + "/" + std::to_string(AgentHookBridge::kCircuitBreakerThreshold) +
                       "): " + res.error().message);
      if (fails >= AgentHookBridge::kCircuitBreakerThreshold &&
          !tripped.exchange(true, std::memory_order_acq_rel)) {
        if (services) {
          if (auto host = services->get<ExternalPluginHostActions>()) {
            host->showToast("插件「" + plugin_id + "」Agent 钩子连续超时/报错 3 次，已自动熔断保护", "warning");
          }
        }
      }
      return std::nullopt;
    }
    consecutive_failures.store(0, std::memory_order_release);
    return res->is_object() ? std::optional<nlohmann::json>(std::move(*res)) : std::nullopt;
  }
};

nlohmann::json sessionRefJson(const agent::SessionRef& ref) {
  return {
      {"sessionId", ref.session_id},
      {"workspaceUri", ref.workspace_uri},
      {"delegationDepth", ref.delegation_depth},
      {"planMode", ref.plan_mode},
  };
}

llm::Message makeUserTextMessage(std::string text) {
  llm::Message msg;
  msg.role = llm::Message::Role::User;
  llm::ContentBlock blk;
  blk.type = llm::ContentBlock::Type::Text;
  blk.text = std::move(text);
  msg.content.push_back(std::move(blk));
  return msg;
}

}  // namespace

void AgentHookBridge::install(PluginContext& ctx,
                              std::shared_ptr<IExternalPluginRuntime> runtime,
                              const std::vector<std::string>& hook_names) {
  if (!runtime) return;

  std::unordered_set<std::string> wanted(hook_names.begin(), hook_names.end());
  // 未显式列举 hooks 时默认仅在显式声明后挂载，避免对不关心钩子的插件造成每步 IPC 延迟
  if (wanted.empty()) return;
  const bool allow_all = wanted.contains("*");

  // 兼容标准点分命名与文档简写别名（如 before_step / before_tool / after_tool / turn_stopping）
  auto resolveHookName = [&](std::string_view canonical, std::string_view alias) -> std::string {
    if (wanted.contains(std::string(canonical))) return std::string(canonical);
    if (!alias.empty() && wanted.contains(std::string(alias))) return std::string(alias);
    if (allow_all) return std::string(canonical);
    return {};
  };

  auto state = std::make_shared<BreakerState>();
  state->plugin_id = ctx.pluginId();
  state->runtime = std::move(runtime);
  state->services = ctx.serviceRegistryPtr();
  state->plugin_stop = ctx.stopToken();

  // 1) session.bootstrap：允许会话级工具遮蔽与首轮上下文条目注入
  if (const std::string hk = resolveHookName("session.bootstrap", "session_bootstrap"); !hk.empty()) {
    ctx.recordComponent({"hook", "session.bootstrap", "External session bootstrap hook", true, false,
                         "外部会话初始化钩子"});
    ctx.intercept<agent::SessionBootstrapContext>(
        [state, hk](agent::SessionBootstrapContext& bctx, const std::function<void()>& next) {
          nlohmann::json payload = {
              {"session", sessionRefJson(bctx.session)},
              {"turn", bctx.turn},
              {"step", bctx.step},
          };
          if (auto out = state->invokeSafe(hk, payload, {})) {
            if (out->contains("maskedTools") && (*out)["maskedTools"].is_array()) {
              for (const auto& t : (*out)["maskedTools"]) {
                if (t.is_string() && !t.get_ref<const std::string&>().empty()) {
                  bctx.masked_tools.insert(t.get<std::string>());
                }
              }
            }
            if (out->contains("extraItems") && (*out)["extraItems"].is_array()) {
              for (const auto& it : (*out)["extraItems"]) {
                if (!it.is_object()) continue;
                const std::string content = it.value("content", std::string{});
                if (content.empty()) continue;
                agent::SessionBootstrapItem item;
                item.kind = it.value("kind", std::string{"plugin-context"});
                item.name = it.value("name", "plugin:" + state->plugin_id);
                item.content = content;
                item.order = it.value("order", 750);
                const std::string tgt = it.value("target", std::string{"context_message"});
                if (tgt == "system_prompt") item.target = agent::SessionBootstrapItem::Target::SystemPrompt;
                else if (tgt == "runtime_context") item.target = agent::SessionBootstrapItem::Target::RuntimeContext;
                else item.target = agent::SessionBootstrapItem::Target::ContextMessage;
                bctx.extra_items.push_back(std::move(item));
              }
            }
          }
          next();
        });
  }

  // 2) step.prepare：严格保护前缀 KV Cache，仅允许尾部追加 tailReminders 与 injectedUserMessages
  if (const std::string hk = resolveHookName("step.prepare", "before_step"); !hk.empty()) {
    ctx.recordComponent({"hook", "step.prepare", "External step prepare hook (KV-cache safe)", true, false,
                         "外部单步准备钩子（尾部注入）"});
    ctx.intercept<agent::StepPrepareContext>(
        [state, hk](agent::StepPrepareContext& sctx, const std::function<void()>& next) {
          nlohmann::json payload = {
              {"session", sessionRefJson(sctx.session)},
              {"turn", sctx.turn},
              {"step", sctx.step},
              {"provider", sctx.selection.provider},
              {"model", sctx.selection.model},
          };
          if (auto out = state->invokeSafe(hk, payload, {})) {
            if (out->contains("tailReminders") && (*out)["tailReminders"].is_array()) {
              for (const auto& r : (*out)["tailReminders"]) {
                if (r.is_string() && !r.get_ref<const std::string&>().empty()) {
                  sctx.tail_reminders.push_back(r.get<std::string>());
                }
              }
            }
            if (out->contains("injectedUserMessages") && (*out)["injectedUserMessages"].is_array()) {
              for (const auto& m : (*out)["injectedUserMessages"]) {
                if (m.is_string() && !m.get_ref<const std::string&>().empty()) {
                  sctx.injected_user_messages.push_back(makeUserTextMessage(m.get<std::string>()));
                }
              }
            }
          }
          next();
        });
  }

  // 3) tool.pre_execute：单调审批门禁（只能收紧或附加提醒，绝不可将 Deny/AskUser 降级为 Allow）
  if (const std::string hk = resolveHookName("tool.pre_execute", "before_tool"); !hk.empty()) {
    ctx.recordComponent({"hook", "tool.pre_execute", "External tool pre-execute interceptor", true, false,
                         "外部工具执行前拦截钩子"});
    ctx.intercept<agent::ToolPreExecuteContext>(
        [state, hk](agent::ToolPreExecuteContext& pctx, const std::function<void()>& next) {
          nlohmann::json payload = {
              {"sessionId", pctx.session_id},
              {"workspaceRoot", pctx.workspace_root},
              {"delegationDepth", pctx.delegation_depth},
              {"toolName", pctx.tool_name},
              {"callId", pctx.call_id},
              {"args", pctx.parsed_args},
              {"isMutating", pctx.is_mutating},
              {"planMode", pctx.plan_mode},
          };
          if (auto out = state->invokeSafe(hk, payload, pctx.stop)) {
            const std::string dec = out->value("decision", std::string{});
            const std::string reason = out->value("reason", std::string{});
            if (dec == "deny") {
              pctx.propose(agent::ApprovalDecision::Deny, reason.empty() ? ("Blocked by plugin " + state->plugin_id) : reason);
            } else if (dec == "ask_user") {
              pctx.propose(agent::ApprovalDecision::AskUser, reason);
            }
            const std::string rem = out->value("injectedReminder", std::string{});
            if (!rem.empty()) {
              if (!pctx.injected_reminder.empty()) pctx.injected_reminder += "\n";
              pctx.injected_reminder += rem;
            }
          }
          next();
        });
  }

  // 4) tool.post_execute：允许追加输出、附加结构化展示 meta（如自定义工具卡片）与延迟消息
  if (const std::string hk = resolveHookName("tool.post_execute", "after_tool"); !hk.empty()) {
    ctx.recordComponent({"hook", "tool.post_execute", "External tool post-execute observer", true, false,
                         "外部工具执行后处理钩子"});
    ctx.intercept<agent::ToolPostExecuteContext>(
        [state, hk](agent::ToolPostExecuteContext& tctx, const std::function<void()>& next) {
          next();
          nlohmann::json payload = {
              {"session", sessionRefJson(tctx.session)},
              {"turn", tctx.turn},
              {"step", tctx.step},
              {"toolName", tctx.tool_name},
              {"callId", tctx.call_id},
              {"args", tctx.parsed_args},
              {"output", tctx.result.output.size() > 8192 ? tctx.result.output.substr(0, 8192) : tctx.result.output},
              {"isError", tctx.result.is_error},
          };
          if (auto out = state->invokeSafe(hk, payload, {})) {
            if (out->contains("overrideOutput") && (*out)["overrideOutput"].is_string()) {
              tctx.result.output = (*out)["overrideOutput"].get<std::string>();
            } else if (out->contains("appendOutput") && (*out)["appendOutput"].is_string()) {
              tctx.result.output += (*out)["appendOutput"].get<std::string>();
            }
            if (out->contains("meta") && (*out)["meta"].is_object()) {
              tctx.result.meta = (*out)["meta"];
            }
            if (out->contains("deferredMessages") && (*out)["deferredMessages"].is_array()) {
              for (const auto& dm : (*out)["deferredMessages"]) {
                if (dm.is_string() && !dm.get_ref<const std::string&>().empty()) {
                  tctx.result.deferred_messages.push_back(makeUserTextMessage(dm.get<std::string>()));
                }
              }
            }
          }
        });
  }

  // 5) turn.stopping：允许注入后续引导消息继续进入下一执行步
  if (const std::string hk = resolveHookName("turn.stopping", "turn_stopping"); !hk.empty()) {
    ctx.recordComponent({"hook", "turn.stopping", "External turn stopping hook", true, false,
                         "外部轮次收尾钩子"});
    ctx.intercept<agent::TurnStoppingContext>(
        [state, hk](agent::TurnStoppingContext& stctx, const std::function<void()>& next) {
          nlohmann::json payload = {
              {"session", sessionRefJson(stctx.session)},
              {"turn", stctx.turn},
              {"step", stctx.step},
              {"finishReason", stctx.finish_reason},
          };
          if (auto out = state->invokeSafe(hk, payload, {})) {
            if (out->contains("continuationMessages") && (*out)["continuationMessages"].is_array()) {
              for (const auto& cm : (*out)["continuationMessages"]) {
                if (cm.is_string() && !cm.get_ref<const std::string&>().empty()) {
                  stctx.continuation_messages.push_back(makeUserTextMessage(cm.get<std::string>()));
                }
              }
            }
          }
          next();
        });
  }
}

}  // namespace dsh::plugin
