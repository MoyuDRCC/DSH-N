#include "agent/multi/async_agents.h"

#include "agent/subagent_events.h"
#include "agent/surface.h"
#include "base/crypto.h"
#include "base/time_utils.h"
#include "base/utf.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <deque>
#include <unordered_set>

namespace dsh::agent::async_agent_detail {

inline constexpr std::string_view kEmptyFinalReply = "(subagent completed with empty text output)";
inline std::atomic<int> g_live_async_registries{0};

// 按结算原因生成父会话可读的一句话状态
inline std::string settlementSummaryLine(std::string_view child_name, std::string_view stop_reason) {
  const std::string subject = "Background subagent " + std::string(child_name);
  if (stop_reason == "completed") return subject + " finished and will do no further work unless you send it more.";
  if (stop_reason == "aborted") return subject + " was stopped before it finished.";
  if (stop_reason == "max-tokens") return subject + " ran out of room before it finished.";
  if (stop_reason == "refusal") return subject + " declined the task.";
  if (stop_reason == "error") return subject + " failed before it finished.";
  return subject + " ended abnormally (" + std::string(stop_reason) + ") before it finished.";
}

// 将 AgentLoop 的错误结果归类为 stopReason 枚举（无法精确判定时归入 error）
inline std::string classifyStopReason(const Result<void>& res) {
  if (res) return "completed";
  const Error& err = res.error();
  auto icontains = [](std::string_view hay, std::string_view needle) {
    std::string h(hay), n(needle);
    for (auto& c : h) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    for (auto& c : n) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return h.find(n) != std::string::npos;
  };
  if (err.domain == ErrorDomain::Cancelled || icontains(err.code, "cancel") || icontains(err.code, "abort") ||
      icontains(err.code, "interrupt")) {
    return "aborted";
  }
  if (icontains(err.code, "refus") || icontains(err.code, "declined")) return "refusal";
  if (icontains(err.code, "max-token") || icontains(err.code, "max_token") || icontains(err.code, "maxtoken") ||
      icontains(err.code, "token_limit") || icontains(err.code, "max_output")) {
    return "max-tokens";
  }
  return "error";
}

// 终止原因以本轮自己账本的最后一条 turn/end.reason 为准；
// reason.error.code 只在该 kind 为 error 时用于识别拒绝/配额等细分。
inline std::string resolveStopReason(const std::shared_ptr<AgentLoop>& loop, const Result<void>& res,
                              compat::SessionSeq after_seq, size_t fallback_index) {
  std::string kind;
  std::string error_code;
  if (loop) {
    loop->withEventsRead([&](const std::vector<compat::SessionEvent>& evs) {
      // 事件列表可能被 SurfaceReplace 剪枝删掉前缀，下标会失效；改用本轮开始前的 seq 水位过滤。
      bool any_seq = false;
      for (const auto& e : evs) {
        if (e.seq != 0) { any_seq = true; break; }
      }
      for (size_t i = 0; i < evs.size(); ++i) {
        const auto& ev = evs[i];
        if (any_seq ? (ev.seq != 0 && ev.seq <= after_seq) : i < fallback_index) continue;
        if (ev.type != "turn/end" || !ev.data.is_object() || !ev.data.contains("reason") ||
            !ev.data["reason"].is_object()) {
          continue;
        }
        const auto& reason = ev.data["reason"];
        if (reason.contains("kind") && reason["kind"].is_string()) {
          kind = reason["kind"].get<std::string>();
          error_code.clear();
          if (kind == "error" && reason.contains("error") && reason["error"].is_object()) {
            error_code = reason["error"].value("code", std::string{});
          }
        }
      }
    });
  }
  if (kind == "max-tokens") return "max-tokens";
  if (kind == "aborted" || kind == "interrupted") return "aborted";
  if (kind == "blocked") return "refusal";
  if (kind == "error") {
    if (!error_code.empty()) {
      Result<void> synthetic = Error::make(ErrorDomain::Llm, error_code, error_code);
      const std::string refined = classifyStopReason(synthetic);
      if (refined != "completed") return refined;
    }
    return "error";
  }
  if (kind == "completed") {
    // 记录为完成但本轮实际返回错误（如工具/落盘失败）时，失败优先
    return res ? "completed" : classifyStopReason(res);
  }
  if (!kind.empty()) return "error";
  return classifyStopReason(res);
}

// 从子会话持久化日志重建冷恢复选项：优先子会话 header + model/selection + descriptor，不沿用父会话当前模型选择
inline AgentOptions buildColdChildOptions(SessionManager& sm, std::string_view child_id, const AgentLoop& fallback,
                                          std::weak_ptr<SessionManager> manager = {}) {
  const AgentOptions fb = fallback.options();
  AgentOptions opts;
  // 非策略运行时管线字段沿用调用方；策略状态（模型/权限/沙箱/Plan/预设）只从子会话日志重建
  opts.world = fb.world;
  opts.world_resolver = fb.world_resolver;
  opts.workspace_registry = fb.workspace_registry;
  opts.ui_locale = fb.ui_locale;
  opts.max_steps_per_turn = fb.max_steps_per_turn;
  opts.session_log_upload_enabled = fb.session_log_upload_enabled;
  opts.disable_progress_updates = fb.disable_progress_updates;
  opts.include_harness_identity = fb.include_harness_identity;
  opts.include_runtime_context = fb.include_runtime_context;
  opts.prompt_live_settings = fb.prompt_live_settings;
  opts.context_gov = fb.context_gov;
  std::string preset;
  bool saw_model = false;
  bool saw_role = false;
  const auto hdr = sm.findKnownHeader(child_id);
  if (hdr.has_value()) {
    if (hdr->cwd.has_value() && !hdr->cwd->empty()) opts.workspace_root = *hdr->cwd;
    if (hdr->agent_preset.has_value() && !hdr->agent_preset->empty()) preset = *hdr->agent_preset;
    if (hdr->origin.has_value() && *hdr->origin == "subagent" && hdr->parent_session.has_value()) {
      opts.creator_session_manager = manager;
      opts.creator_session_id = *hdr->parent_session;
    }
  }
  const auto evs = sm.readKnownSessionEvents(child_id);
  for (const auto& ev : evs) {
    if (!ev.data.is_object()) continue;
    if (ev.type == "subagent/descriptor") {
      const std::string label = ev.data.value("label", std::string{});
      if (!label.empty()) {
        opts.subagent_role = label;
        saw_role = true;
      }
    } else if (ev.type == "agent-preset/selected") {
      const std::string p = ev.data.value("agentPreset", std::string{});
      if (!p.empty()) preset = p;
    } else if (ev.type == "model/selection") {
      const std::string prov = ev.data.value("provider", std::string{});
      const std::string model = ev.data.value("model", std::string{});
      if (!prov.empty() && !model.empty()) {
        if (!saw_model) opts.selection = fb.selection;
        opts.selection.provider = prov;
        opts.selection.model = model;
        if (ev.data.contains("reasoningEffort") && ev.data["reasoningEffort"].is_string()) {
          opts.selection.reasoning_effort = ev.data["reasoningEffort"].get<std::string>();
        } else if (ev.data.contains("reasoningEffort") && ev.data["reasoningEffort"].is_null()) {
          opts.selection.reasoning_effort.clear();
        } else {
          opts.selection.reasoning_effort = "off";
        }
        if (ev.data.contains("maxTokens") && ev.data["maxTokens"].is_number_integer()) {
          opts.selection.max_tokens = ev.data["maxTokens"].get<int>();
        }
        if (ev.data.contains("temperature") && ev.data["temperature"].is_number()) {
          opts.selection.temperature = ev.data["temperature"].get<double>();
        }
        saw_model = true;
      }
    } else if (ev.type == "permission/preset") {
      const std::string p = ev.data.value("preset", std::string{});
      if (p == "read-only") {
        opts.permission_preset = p;
        opts.sandbox_mode = SandboxMode::ReadOnly;
      } else if (p == "workspace-write") {
        opts.permission_preset = p;
        opts.sandbox_mode = SandboxMode::WorkspaceWrite;
      } else if (p == "danger-full-access") {
        opts.permission_preset = p;
        opts.sandbox_mode = SandboxMode::DangerFullAccess;
      } else if (p == "auto") {
        opts.permission_preset = p;
      }
    } else if (ev.type == "sandbox/mode") {
      const std::string m = ev.data.value("mode", std::string{});
      if (m == "read-only") opts.sandbox_mode = SandboxMode::ReadOnly;
      else if (m == "workspace-write") opts.sandbox_mode = SandboxMode::WorkspaceWrite;
      else if (m == "danger-full-access") opts.sandbox_mode = SandboxMode::DangerFullAccess;
    } else if (ev.type == "plan/mode" && ev.data.contains("active") && ev.data["active"].is_boolean()) {
      opts.plan_mode = ev.data["active"].get<bool>();
    }
  }
  if (!saw_model) opts.selection = fb.selection;
  opts.preset = !preset.empty() ? preset : fb.preset;
  if (opts.workspace_root.empty()) opts.workspace_root = fb.workspace_root;
  if (!saw_role) opts.subagent_role = fb.subagent_role;
  opts.system_prompt.clear();
  // 委派子代理永远固定非交互审批边界
  opts.approval_policy = "never";
  opts.pin_approval_never = true;
  opts.interaction_gate = nullptr;
  return opts;
}

}  // namespace dsh::agent::async_agent_detail
