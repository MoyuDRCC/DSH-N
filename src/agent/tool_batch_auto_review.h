#pragma once

#include "agent/tool_batch.h"
#include "base/crypto.h"
#include "base/time_utils.h"

#include <algorithm>
#include <utility>
#include <vector>

namespace dsh::agent::detail {

struct BatchAutoReviewResult {
  bool reviewed = false;
  bool allowed = false;  // 全部调用放行（无任何拒绝/停止/失败/取消）
  std::vector<ToolBatchVerdict> verdicts;
};

// 批级自动审查：整条助手回复一次性裁决；集成缺失整批 AUTO_PRESET_UNAVAILABLE；
// 审查失败有人值守只问一次；同批任一拒绝则其余放行调用统一转为 AUTO_REVIEW_STOPPED。
inline BatchAutoReviewResult runBatchAutoReview(const BatchExecutionEnv& env,
                                                const std::vector<llm::ContentBlock>& tool_calls) {
  BatchAutoReviewResult out;
  out.reviewed = true;
  const size_t total = tool_calls.size();
  ToolBatchPreExecuteContext review;
  review.session = env.session;
  review.turn = env.turn;
  review.step = env.step;
  review.world = env.resolve_world ? env.resolve_world() : nullptr;
  review.stop = env.turn_stop;
  for (const auto& tc : tool_calls) {
    ToolBatchPreExecuteContext::Call call;
    call.call_id = tc.tool_call_id;
    call.tool_name = tc.tool_name;
    call.raw_arguments = tc.tool_arguments;
    try {
      call.parsed_args = tc.tool_arguments.empty() ? nlohmann::json::object()
                                                  : nlohmann::json::parse(tc.tool_arguments);
      if (!call.parsed_args.is_object()) call.parsed_args = nlohmann::json::object();
    } catch (...) {
      call.parsed_args = nlohmann::json::object();
    }
    const auto tool = env.tools ? env.tools->find(tc.tool_name) : nullptr;
    call.is_mutating = (call.tool_name == "run_code" || !tool) ? true : tool->isMutating();
    review.calls.push_back(std::move(call));
  }
  if (env.bus) {
    env.bus->runWaterfall<ToolBatchPreExecuteContext>(review, [](ToolBatchPreExecuteContext&) {});
  }
  if (!review.reviewed || review.verdicts.size() != total) {
    // 未挂载 Auto 审查集成（插件停用/未加载/组件关闭）：整批以 AUTO_PRESET_UNAVAILABLE 拒绝
    ToolBatchVerdict unavailable;
    unavailable.kind = ToolBatchVerdict::Kind::Deny;
    unavailable.message = "Auto mode is not available, so this call was not executed.";
    unavailable.error_name = "AutoPresetUnavailableError";
    unavailable.error_code = "AUTO_PRESET_UNAVAILABLE";
    unavailable.decider = "nobody";
    out.verdicts.assign(total, unavailable);
    return out;
  }
  out.verdicts = std::move(review.verdicts);
  auto& verdicts = out.verdicts;

  // 审查失败：有人值守会话整批只询问一次；用户拒绝整批 USER_REJECTED，无人可问整批 FAILED。
  const bool any_failed = std::any_of(verdicts.begin(), verdicts.end(),
                                      [](const ToolBatchVerdict& v) { return v.kind == ToolBatchVerdict::Kind::Failed; });
  if (any_failed) {
    std::string failure;
    for (const auto& v : verdicts) {
      if (v.kind == ToolBatchVerdict::Kind::Failed) {
        failure = v.failure;
        break;
      }
    }
    const bool can_ask = !env.pin_approval_never && env.approval_policy != "never" && env.approval_cb != nullptr;
    bool approved = false;
    bool rejected_by_user = false;
    bool cancelled = env.turn_stop.stop_requested();
    if (!cancelled && can_ask) {
      const ToolBatchPreExecuteContext::Call& first_call = review.calls.front();
      const std::string approval_id = crypto::randomUuidV4();
      if (env.append_event) {
        (void)env.append_event({"approval/asked", 0, nowEpochMs(),
                                {{"id", approval_id},
                                 {"toolName", first_call.tool_name},
                                 {"callId", first_call.call_id}}});
      }
      ToolPreExecuteContext ask;
      ask.session_id = env.session.session_id;
      ask.workspace_root = env.session.workspace_uri;
      ask.delegation_depth = env.session.delegation_depth;
      ask.tool_name = first_call.tool_name;
      ask.call_id = first_call.call_id;
      ask.raw_arguments = first_call.raw_arguments;
      ask.parsed_args = first_call.parsed_args;
      ask.plan_mode = env.session.plan_mode;
      ask.stop = env.turn_stop;
      ask.block_reason = "The auto-permission reviewer couldn't review " + std::to_string(total) +
                          " tool call(s) in this response: " + failure;
      std::string deny_reason;
      approved = env.approval_cb(ask, deny_reason);
      std::string outcome_str = approved ? "allowed-once" : "rejected";
      if (!approved && env.turn_stop.stop_requested()) {
        outcome_str = "cancelled";
        cancelled = true;
      }
      rejected_by_user = !approved && !cancelled;
      if (env.append_event) {
        (void)env.append_event({"approval/decided", 0, nowEpochMs(), {{"id", approval_id}, {"outcome", outcome_str}}});
      }
    }
    if (cancelled) {
      for (auto& v : verdicts) {
        v.kind = ToolBatchVerdict::Kind::Cancel;
        v.decider = "user";
      }
    } else if (approved) {
      for (auto& v : verdicts) {
        v.kind = ToolBatchVerdict::Kind::Allow;
        v.decider = "user";  // 审查失败后由用户放行：盾牌按“用户已允许”展示
        v.message.clear();
        v.error_name.clear();
        v.error_code.clear();
        v.failure.clear();
        v.error_reason.clear();
      }
    } else {
      for (size_t i = 0; i < verdicts.size(); ++i) {
        auto& v = verdicts[i];
        const std::string position = std::to_string(i + 1);
        v.kind = ToolBatchVerdict::Kind::Deny;
        if (rejected_by_user) {
          v.message = "The user rejected call " + position +
                      " of your response after the auto-permission reviewer couldn't review it (" + failure +
                      "); it was not executed.";
          v.error_name = "AutoReviewUserRejectedError";
          v.error_code = "AUTO_REVIEW_USER_REJECTED";
          v.decider = "user";
        } else {
          v.message = "The auto-permission reviewer couldn't review call " + position +
                      " of your response, so it was not executed: " + failure +
                      ". You cannot fix the reviewer. If this keeps happening, wrap up your work and stop.";
          v.error_name = "AutoReviewFailedError";
          v.error_code = "AUTO_REVIEW_FAILED";
          v.decider = "nobody";
        }
        // 上游 error.reason：审查失败/用户拒绝时只放 technical failure.message
        v.error_reason = failure;
        v.failure.clear();
      }
    }
  }

  // 同批任一调用被拒（或停止/失败/取消）：其余被放行的调用统一标记为已停止并补全停止结果
  std::vector<size_t> denied_positions;
  bool any_blocking = false;
  for (size_t i = 0; i < verdicts.size(); ++i) {
    const auto kind = verdicts[i].kind;
    if (kind != ToolBatchVerdict::Kind::Allow) any_blocking = true;
    if (kind == ToolBatchVerdict::Kind::Deny) denied_positions.push_back(i + 1);
  }
  if (any_blocking) {
    auto listIndices = [](const std::vector<size_t>& indices) {
      std::string out;
      for (size_t i = 0; i < indices.size(); ++i) {
        if (i > 0) out += (i + 1 == indices.size()) ? " and " : ", ";
        out += std::to_string(indices[i]);
      }
      return out;
    };
    for (size_t i = 0; i < verdicts.size(); ++i) {
      auto& v = verdicts[i];
      if (v.kind != ToolBatchVerdict::Kind::Allow) continue;
      v.kind = ToolBatchVerdict::Kind::Stopped;
      v.message = "The auto-permission reviewer allowed call " + std::to_string(i + 1) +
                  " of your response, but it was not executed because it rejected " +
                  (denied_positions.size() == 1 ? "call " : "calls ") + listIndices(denied_positions) +
                  " in the same response. Make this call again on its own if it is still needed.";
      v.error_name = "AutoReviewStoppedError";
      v.error_code = "AUTO_REVIEW_STOPPED";
      // 上游 error.reason：逐个被拒调用的 "Call N: rationale" 列表
      std::string reasons;
      for (const size_t pos : denied_positions) {
        if (!reasons.empty()) reasons += "\n";
        reasons += "Call " + std::to_string(pos) + ": " + verdicts[pos - 1].error_reason;
      }
      v.error_reason = std::move(reasons);
      v.failure.clear();
    }
    out.allowed = false;
  } else {
    out.allowed = true;
  }
  return out;
}

// 将批级裁决写入工具结果；返回是否拦截（被拦截调用不执行预检与工具本体）
inline bool applyBatchVerdict(const ToolBatchVerdict& verdict, ToolResult& result, bool& aborted) {
  if (verdict.kind == ToolBatchVerdict::Kind::Allow) return false;
  if (verdict.kind == ToolBatchVerdict::Kind::Cancel) {
    aborted = true;
    result = {"Tool execution cancelled by user", true};
  } else {
    result = {verdict.message, true};
    result.error_name = verdict.error_name;
    result.error_code = verdict.error_code;
  }
  return true;
}

// 将一条批裁决转换为 tool/result.meta.autoReview（工具行盾牌读取的每调用审查事实）
inline nlohmann::json autoReviewMetaOf(const ToolBatchVerdict& v) {
  std::string decider = v.decider;
  if (decider.empty()) {
    decider = (v.kind == ToolBatchVerdict::Kind::Allow && v.risk.empty()) ? "safe-call" : "reviewer";
  }
  std::string outcome = "allowed";
  if (v.kind == ToolBatchVerdict::Kind::Stopped) {
    outcome = "stopped";
  } else if (v.kind == ToolBatchVerdict::Kind::Deny) {
    outcome = decider == "nobody" ? "not-run" : "rejected";
  } else if (v.kind == ToolBatchVerdict::Kind::Cancel || v.kind == ToolBatchVerdict::Kind::Failed) {
    outcome = "not-run";
  }
  nlohmann::json meta = {{"decider", decider}, {"outcome", outcome}};
  if (!v.risk.empty()) meta["risk"] = v.risk;
  if (!v.user_approval.empty()) meta["approval"] = v.user_approval;
  return meta;
}

}  // namespace dsh::agent::detail
