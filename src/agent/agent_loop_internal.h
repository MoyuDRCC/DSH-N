#pragma once

#include "agent/agent_loop.h"

#include "base/crypto.h"
#include "base/time_utils.h"
#include "llm/types.h"

#include <nlohmann/json.hpp>

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace dsh::agent {

// 单步 LLM 流式调用结果（executeStepLlmWithRetry 填充，runSingleTurn 消费）
struct AgentLoop::StepLlmOutcome {
  llm::AssistantStreamAccumulator acc;
  std::string recorded_prefix_digest;
  bool aborted = false;
  bool attempt_already_appended = false;  // 已写 assistant/attempt（失败或重试结算），取消时勿再写 interrupted
  std::optional<Error> error;
};

}  // namespace dsh::agent

// AgentLoop 各编译单元共享的内部工具：通知消息构造与请求路由识别
namespace dsh::agent::detail {

inline int64_t nowMs() { return nowEpochMs(); }

// 将运行时/落盘审批策略映射为给模型阅读的自然语言策略名称
inline std::string approvalPolicyNoticeLabel(std::string_view policy) {
  if (policy == "never" || policy == "danger-full-access") {
    return "never ask the user for approval";
  }
  return "ask the user for approval";
}

// 构造审批策略变更通知消息（source.kind 为 user-approval）
inline llm::Message buildApprovalPolicyNoticeMessage(std::string_view prev_policy, std::string_view next_policy) {
  const std::string prev_label = approvalPolicyNoticeLabel(prev_policy);
  const std::string next_label = approvalPolicyNoticeLabel(next_policy);
  llm::Message msg;
  msg.id = "msg-" + crypto::randomUuidV4();
  msg.role = llm::Message::Role::User;
  msg.source = {{"kind", "user-approval"}};
  msg.content.push_back({
      llm::ContentBlock::Type::Text,
      "The user changed the approval policy from \"" + prev_label + "\" to \"" + next_label + "\".",
  });
  return msg;
}

// 构造 Plan 模式切换叙述消息（source.kind 为 plan-mode，含 form/summary）
inline llm::Message buildPlanModeNoticeMessage(bool active) {
  const std::string text = active
      ? "The user switched this session to plan mode."
      : "The user switched this session back to the default mode.";
  llm::Message msg;
  msg.id = "msg-" + crypto::randomUuidV4();
  msg.role = llm::Message::Role::User;
  msg.source = {{"kind", "plan-mode"}, {"form", "notice"}, {"summary", text}};
  msg.content.push_back({llm::ContentBlock::Type::Text, text});
  return msg;
}

// 从单条 request/header 事件载荷提取规范 (provider, model) 路由及所属配置对象指针
struct RequestHeaderRoute {
  std::string provider;
  std::string model;
  const nlohmann::json* config = nullptr;
};

inline std::optional<RequestHeaderRoute> extractRequestHeaderRoute(const nlohmann::json& data) {
  if (!data.is_object()) return std::nullopt;
  const nlohmann::json* cfg = nullptr;
  if (data.contains("header") && data["header"].is_object() &&
      data["header"].contains("config") && data["header"]["config"].is_object()) {
    cfg = &data["header"]["config"];
  } else if (data.contains("provider") && data.contains("model")) {
    cfg = &data;
  }
  if (!cfg) return std::nullopt;
  std::string prov = llm::jsonStrOr(*cfg, "provider");
  std::string mod = llm::jsonStrOr(*cfg, "model");
  if (prov.empty() || mod.empty()) return std::nullopt;
  return RequestHeaderRoute{std::move(prov), std::move(mod), cfg};
}

// 提取历史末条 request/header 的 (provider, model) 路由
inline std::optional<std::pair<std::string, std::string>> findLastRequestHeaderRoute(
    const std::vector<compat::SessionEvent>& evs) {
  for (auto it = evs.rbegin(); it != evs.rend(); ++it) {
    if (it->type != "request/header") continue;
    if (auto route = extractRequestHeaderRoute(it->data)) {
      return std::make_pair(std::move(route->provider), std::move(route->model));
    }
  }
  return std::nullopt;
}

// 提取末条 request/header 的 (provider, model) 路由，并确认历史中存在至少一条由该模型产出的 assistant/message
inline std::optional<std::pair<std::string, std::string>> findLastAnsweredRequestRoute(
    const std::vector<compat::SessionEvent>& evs) {
  auto prev_route = findLastRequestHeaderRoute(evs);
  if (!prev_route.has_value()) return std::nullopt;
  std::optional<std::pair<std::string, std::string>> cur_header;
  for (const auto& ev : evs) {
    if (ev.type == "request/header") {
      if (auto route = extractRequestHeaderRoute(ev.data)) {
        cur_header = std::make_pair(std::move(route->provider), std::move(route->model));
      }
    } else if (ev.type == "assistant/message" && ev.data.is_object()) {
      std::string prov;
      std::string mod;
      if (ev.data.contains("message") && ev.data["message"].is_object()) {
        const auto& msg = ev.data["message"];
        if (msg.contains("source") && msg["source"].is_object()) {
          prov = llm::jsonStrOr(msg["source"], "provider");
          mod = llm::jsonStrOr(msg["source"], "model");
        }
      }
      if ((prov.empty() || mod.empty()) && cur_header.has_value()) {
        prov = cur_header->first;
        mod = cur_header->second;
      }
      if (prov == prev_route->first && mod == prev_route->second) {
        return prev_route;
      }
    }
  }
  return std::nullopt;
}

}  // namespace dsh::agent::detail
