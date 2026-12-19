#include "exec/tools/workflow_tool.h"

#include "base/time_utils.h"
#include "base/utf.h"
#include "exec/ptc/workflow_js_runtime.h"
#include "exec/runtime/job_manager.h"
#include "llm/types.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <sstream>
#include <thread>

namespace dsh::exec::detail {

namespace {

// 尝试从子智能体回复文本中提取有效 JSON（兼容 ```json 代码块或裸对象/数组）
std::optional<nlohmann::json> extractJsonFromAgentReply(std::string_view raw) {
  auto tryParse = [](std::string_view sv) -> std::optional<nlohmann::json> {
    try {
      return nlohmann::json::parse(sv);
    } catch (...) {
      return std::nullopt;
    }
  };
  if (auto direct = tryParse(raw); direct.has_value()) return direct;

  const size_t fence = raw.find("```");
  if (fence != std::string_view::npos) {
    const size_t nl = raw.find('\n', fence + 3);
    const size_t end = (nl != std::string_view::npos) ? raw.find("```", nl + 1) : std::string_view::npos;
    if (nl != std::string_view::npos && end != std::string_view::npos && end > nl + 1) {
      if (auto fenced = tryParse(raw.substr(nl + 1, end - nl - 1)); fenced.has_value()) return fenced;
    }
  }

  const size_t obj_b = raw.find('{');
  const size_t obj_e = raw.rfind('}');
  if (obj_b != std::string_view::npos && obj_e != std::string_view::npos && obj_e > obj_b) {
    if (auto sub = tryParse(raw.substr(obj_b, obj_e - obj_b + 1)); sub.has_value()) return sub;
  }
  const size_t arr_b = raw.find('[');
  const size_t arr_e = raw.rfind(']');
  if (arr_b != std::string_view::npos && arr_e != std::string_view::npos && arr_e > arr_b) {
    if (auto sub = tryParse(raw.substr(arr_b, arr_e - arr_b + 1)); sub.has_value()) return sub;
  }
  return std::nullopt;
}

class ScriptableWorkflowTool final : public agent::ITool,
                                     public std::enable_shared_from_this<ScriptableWorkflowTool> {
public:
  ScriptableWorkflowTool(agent::ToolRegistry* registry,
                         std::shared_ptr<agent::IExecutionWorld> default_world)
      : registry_(registry), default_world_(std::move(default_world)) {}

  ~ScriptableWorkflowTool() override {
    std::unique_lock lk(bg_mu_);
    bg_cv_.wait(lk, [this]() { return active_bg_ == 0; });
  }

  llm::ToolSchema schema() const override {
    return {
        "workflow",
        "Run an async JavaScript/TypeScript workflow script (with args, phase, log, await agent, agent.task, "
        "await parallel, await parallel_map, await pipeline, await call_tool returning { ok, output, is_error }, and native Promise.all) "
        "or a structured tool step pipeline, returning only the concise final result.",
        {{"type", "object"},
         {"properties", {
             {"description", {{"type", "string"}, {"description", "Concise summary of the workflow goal."}}},
             {"script", {{"type", "string"}, {"description", "Inline async JS/TS workflow script body. Supports top-level await and `return` value (or `log(...)`)."}}},
             {"script_path", {{"type", "string"}, {"description", "Workspace-relative or absolute path to a JS/TS workflow script."}}},
             {"args", {{"type", "object"}, {"description", "JSON object exposed as global `args` inside the script."}}},
             {"timeout_ms", {{"type", "integer"}, {"description", "Workflow timeout in milliseconds (default 600000)."}}},
             {"run_in_background", {{"type", "boolean"}, {"description", "Run asynchronously as a managed background job."}}},
             {"steps", {{"type", "array"},
                        {"description", "Optional structured sequential tool invocations: [{ id?, tool, args }]."},
                        {"items", {{"type", "object"},
                                   {"properties", {
                                       {"id", {{"type", "string"}}},
                                       {"tool", {{"type", "string"}}},
                                       {"args", {{"type", "object"}}},
                                   }},
                                   {"required", nlohmann::json::array({"tool"})}}}}},
         }},
         {"required", nlohmann::json::array({"description"})}},
    };
  }

  bool isConcurrencySafe(const nlohmann::json&) const noexcept override { return false; }
  bool spawnsNestedTurn() const noexcept override { return true; }
  int64_t maxTimeoutMs() const noexcept override { return 3'600'000; }

  bool isEnabled(const agent::ToolActivationContext& act) const noexcept override {
    return act.preset != "minimal";
  }

  std::string promptGuidance() const override {
    return "Use `workflow` when orchestrating multi-agent fan-out/fan-in (`parallel` / `parallel_map`), "
           "staged pipelines (`pipeline`), or multi-step scripts so intermediate tool outputs stay out of main chat context.";
  }

  agent::ToolPresentation presentCall(const nlohmann::json& args, std::string_view) const override {
    return {"generic", "执行编排工作流", llm::jsonStrOr(args, "description", "workflow"), {}};
  }

  agent::ToolResult execute(const nlohmann::json& args, const agent::ToolExecutionContext& ctx) override {
    if (!registry_) return {"ToolRegistry unavailable", true};

    // 模式 1：结构化 steps 流水线
    if (args.contains("steps") && args["steps"].is_array() && !args["steps"].empty()) {
      return executeStructuredSteps(args, ctx);
    }

    // 模式 2：QuickJS-NG 异步 JS/TS 工作流脚本（内联 script 或文件 script_path）
    std::string script = llm::jsonStrOr(args, "script");
    const std::string script_path = llm::jsonStrOr(args, "script_path");
    if (script.empty() && !script_path.empty()) {
      auto world = ctx.world ? ctx.world : default_world_;
      if (!world) return {"Execution world unavailable to read script_path", true};
      auto loaded = world->readBinaryFile(script_path, 512u * 1024u);
      if (!loaded) return {"Failed to read script_path '" + script_path + "': " + loaded.error().message, true};
      script = std::move(loaded.value());
    }
    if (script.empty()) {
      return {"workflow requires 'script', 'script_path', or a non-empty 'steps' array", true};
    }

    const std::string desc = llm::jsonStrOr(args, "description", "workflow");
    const nlohmann::json wf_args =
        (args.contains("args") && args["args"].is_object()) ? args["args"] : nlohmann::json::object();
    const int64_t raw_timeout =
        (args.contains("timeout_ms") && args["timeout_ms"].is_number_integer()) ? args["timeout_ms"].get<int64_t>() : 600'000;
    const int64_t timeout_ms = std::clamp<int64_t>(raw_timeout, 5'000, 3'600'000);
    const bool run_bg = llm::jsonBoolOr(args, "run_in_background", false);
    const std::string run_id = "wf_" + std::to_string(next_run_id_.fetch_add(1, std::memory_order_relaxed));

    if (run_bg) {
      return launchBackgroundScript(run_id, desc, std::move(script), wf_args, timeout_ms, ctx);
    }

    return runScriptSync(run_id, desc, script, wf_args, timeout_ms, ctx, nullptr, ctx.stop);
  }

private:
  agent::ToolResult executeStructuredSteps(const nlohmann::json& args, const agent::ToolExecutionContext& ctx) {
    std::ostringstream summary;
    nlohmann::json step_outcomes = nlohmann::json::array();
    std::vector<llm::Message> collected_deferred;
    bool conclude = false;
    std::optional<bool> next_plan_mode;
    std::optional<nlohmann::json> promoted_meta;
    int idx = 0;

    for (const auto& step : args["steps"]) {
      if (ctx.stop.stop_requested()) return {"Workflow cancelled", true};
      if (!step.is_object()) continue;
      ++idx;
      const std::string tname = step.value("tool", std::string{});
      const std::string sid = step.value("id", "step_" + std::to_string(idx));
      const nlohmann::json sargs =
          (step.contains("args") && step["args"].is_object()) ? step["args"] : nlohmann::json::object();

      if (tname == "workflow" || tname == "run_workflow" || tname == "run_code") {
        return {"Recursive workflow invocation is forbidden in step '" + sid + "'", true};
      }
      auto tool = registry_->find(tname);
      if (!tool) return {"Unknown tool '" + tname + "' in workflow step '" + sid + "'", true};

      agent::ToolResult r = invokeSingleTool(sid, tname, sargs, ctx);
      step_outcomes.push_back({{"id", sid}, {"tool", tname}, {"isError", r.is_error}});
      summary << "[" << sid << " · " << tname << "] "
              << utf::truncateUtf8Safe(r.output, 600, " …[truncated]") << "\n";
      for (auto& dm : r.deferred_messages) collected_deferred.push_back(std::move(dm));
      if (r.is_error) {
        agent::ToolResult err_out{summary.str(), true, nlohmann::json{{"cardType", "workflow"}, {"steps", std::move(step_outcomes)}}};
        err_out.deferred_messages = std::move(collected_deferred);
        return err_out;
      }
      if (r.next_plan_mode.has_value()) {
        next_plan_mode = r.next_plan_mode;
      }
      if (r.conclude_turn) {
        conclude = true;
        if (r.meta.has_value()) promoted_meta = std::move(r.meta);
        break;
      }
    }

    agent::ToolResult final_out;
    final_out.output = summary.str();
    final_out.conclude_turn = conclude;
    final_out.next_plan_mode = next_plan_mode;
    final_out.deferred_messages = std::move(collected_deferred);
    final_out.meta = promoted_meta.has_value()
                         ? std::move(*promoted_meta)
                         : nlohmann::json{{"cardType", "workflow"}, {"steps", std::move(step_outcomes)}};
    return final_out;
  }

  agent::ToolResult invokeSingleTool(std::string_view sub_id,
                                     std::string_view tool_name,
                                     const nlohmann::json& tool_args,
                                     const agent::ToolExecutionContext& ctx,
                                     std::stop_token call_stop = {}) {
    if (tool_name == "workflow" || tool_name == "run_workflow" || tool_name == "run_code") {
      return {"Recursive workflow invocation is forbidden", true};
    }
    if (ctx.invoke_guarded_subcall) {
      return ctx.invoke_guarded_subcall(sub_id, tool_name, tool_args, call_stop);
    }
    auto tool = registry_->find(tool_name);
    if (!tool) return {"Unknown tool '" + std::string(tool_name) + "'", true};
    agent::ToolActivationContext act;
    act.preset = ctx.preset;
    act.delegation_depth = ctx.delegation_depth;
    act.plan_mode = ctx.plan_mode;
    act.plan_entered = ctx.plan_mode;
    act.model_supports_images = ctx.model_supports_images;
    act.team_mode = false;
    act.session_id = ctx.session_id;
    if (!tool->isEnabled(act)) return {"Tool '" + std::string(tool_name) + "' is not enabled", true};
    // Plan 模式通过双段提示词与常规沙箱/审批流约束执行边界，此处仅校验沙箱提权请求
    const auto cur_sandbox = ctx.world ? ctx.world->sandboxMode() : agent::SandboxMode::WorkspaceWrite;
    const std::string sp = tool_args.is_object() ? tool_args.value("sandbox_permissions", std::string{}) : std::string{};
    if (agent::isStrictlyWiderSandboxRequest(sp, cur_sandbox)) {
      return {"APPROVAL_DENIED: Widening sandbox_permissions requires an active guarded approval channel", true};
    }
    agent::ToolExecutionContext sctx = ctx;
    sctx.call_id = ctx.call_id + ":wf:" + std::string(sub_id);
    if (call_stop.stop_possible()) sctx.stop = call_stop;
    return tool->execute(tool_args, sctx);
  }

  agent::ToolResult runScriptSync(const std::string& run_id,
                                  const std::string& desc,
                                  const std::string& script,
                                  const nlohmann::json& wf_args,
                                  int64_t timeout_ms,
                                  const agent::ToolExecutionContext& ctx,
                                  const std::shared_ptr<VirtualJobHandle>& vjob,
                                  std::stop_token run_stop) {
    const int64_t start_ms = nowEpochMs();
    auto emitEv = [&](std::string_view type, nlohmann::json payload) {
      payload["runId"] = run_id;
      if (ctx.emit_session_event) ctx.emit_session_event(type, std::move(payload));
    };

    emitEv("tool-workflow/run-start", {{"name", desc.empty() ? run_id : desc}, {"callId", ctx.call_id}});

    std::atomic<int> sub_seq{1};
    std::mutex phases_mu;
    std::vector<std::string> phase_titles;

    WorkflowHostCallbacks host;
    host.on_phase = [&](std::string_view title) {
      {
        std::scoped_lock lk(phases_mu);
        phase_titles.emplace_back(title);
      }
      if (vjob) vjob->appendStdout("[phase] " + std::string(title) + "\n");
      emitEv("tool-workflow/phase", {{"title", std::string(title)}});
    };
    host.on_log = [&](std::string_view msg) {
      if (vjob) vjob->appendStdout(std::string(msg) + "\n");
      emitEv("tool-workflow/log", {{"message", std::string(msg)}});
    };
    host.call_tool = [&](std::string_view tname, const nlohmann::json& targs, std::stop_token cstop) -> WorkflowToolOutcome {
      const std::string sid = "tool_" + std::to_string(sub_seq.fetch_add(1, std::memory_order_relaxed));
      auto r = invokeSingleTool(sid, tname, targs, ctx, cstop);
      return {!r.is_error, std::move(r.output), r.is_error};
    };
    host.run_agent = [&](const WorkflowAgentTask& task, std::stop_token astop) -> WorkflowAgentOutcome {
      WorkflowAgentOutcome out;
      const int64_t t0 = nowEpochMs();
      const int member_seq = sub_seq.fetch_add(1, std::memory_order_relaxed);
      const std::string agent_seq_id = "ag_" + std::to_string(member_seq);
      const std::string role_label = task.role.empty() ? "worker" : task.role;
      const std::string member_label = !task.name.empty() ? task.name : role_label;
      std::string cur_phase;
      {
        std::scoped_lock lk(phases_mu);
        if (!phase_titles.empty()) cur_phase = phase_titles.back();
      }
      nlohmann::json start_ev = {
          {"seq", member_seq},
          {"label", member_label},
          {"agentId", agent_seq_id},
      };
      if (!cur_phase.empty()) start_ev["phase"] = cur_phase;
      emitEv("tool-workflow/agent-start", std::move(start_ev));

      const bool has_schema = task.output_schema.is_object() && !task.output_schema.empty();
      std::string prompt = task.prompt;
      if (has_schema) {
        prompt += "\n\nRespond ONLY with valid JSON matching this JSON Schema:\n" + task.output_schema.dump(2);
      }

      // 若声明了 output_schema 且首轮解析/校验失败，附带错误信息自动重试 1 次
      const int max_attempts = has_schema ? 2 : 1;
      for (int attempt = 0; attempt < max_attempts; ++attempt) {
        if (astop.stop_requested()) {
          out.ok = false;
          out.error = "Workflow agent cancelled or timed out";
          break;
        }
        nlohmann::json sa_args = {
            {"description", !task.name.empty() ? task.name : (role_label + " subtask")},
            {"prompt", prompt},
            // 内部同步委派：workflow 需要拿回最终回答/做 JSON 校验重试，不属于模型可见的激活式协议
            {"__dsh_internal_sync", true},
        };
        if (!task.name.empty()) sa_args["name"] = task.name;
        if (!task.model.empty() && task.model.find('/') != std::string::npos) {
          sa_args["model"] = task.model;
        }

        auto r = invokeSingleTool(agent_seq_id + "_a" + std::to_string(attempt), "subagent", sa_args, ctx, astop);
        if (r.meta.has_value() && r.meta->is_object()) {
          out.child_session_id = llm::jsonStrOr(*r.meta, "childSessionId", out.child_session_id);
        }
        if (r.is_error) {
          out.ok = false;
          out.error = r.output;
          break;
        }
        if (!has_schema) {
          out.ok = true;
          out.value = r.output;
          break;
        }

        auto parsed = extractJsonFromAgentReply(r.output);
        if (!parsed.has_value()) {
          out.ok = false;
          out.error = "Subagent reply did not contain valid JSON";
          prompt = task.prompt + "\n\nYour previous reply was not valid JSON. Return ONLY raw JSON matching schema:\n" +
                   task.output_schema.dump(2);
          continue;
        }
        const std::string verr = validateJsonAgainstSchema(*parsed, task.output_schema);
        if (!verr.empty()) {
          out.ok = false;
          out.error = "JSON schema validation failed: " + verr;
          prompt = task.prompt + "\n\nYour previous JSON failed schema validation (" + verr +
                   "). Return ONLY corrected JSON matching:\n" + task.output_schema.dump(2);
          continue;
        }
        out.ok = true;
        out.value = std::move(*parsed);
        out.error.clear();
        break;
      }

      out.duration_ms = nowEpochMs() - t0;
      nlohmann::json end_ev = {
          {"seq", member_seq},
          {"outcome", out.ok ? "completed" : "failed"},
          {"agentId", agent_seq_id},
          {"durationMs", out.duration_ms},
      };
      if (!out.child_session_id.empty()) end_ev["childId"] = out.child_session_id;
      if (!out.error.empty()) end_ev["error"] = out.error;
      emitEv("tool-workflow/agent-end", std::move(end_ev));
      return out;
    };

    WorkflowScriptRequest req;
    req.script = script;
    req.args = wf_args;
    req.timeout_ms = timeout_ms;
    WorkflowScriptResult sr = runWorkflowJsScript(req, host, run_stop);
    const int64_t elapsed_ms = nowEpochMs() - start_ms;

    std::string final_text;
    if (!sr.ok) {
      final_text = sr.error_text;
      if (!sr.stdout_text.empty()) {
        final_text = sr.stdout_text + "\n[error]\n" + final_text;
      }
    } else if (!sr.result_value.is_null()) {
      final_text = sr.result_value.is_string() ? sr.result_value.get<std::string>() : sr.result_value.dump(2);
      if (!sr.stdout_text.empty()) {
        final_text = sr.stdout_text + "\n" + final_text;
      }
    } else {
      final_text = sr.stdout_text.empty() ? "Workflow completed." : sr.stdout_text;
    }

    if (vjob) {
      if (!sr.ok) vjob->appendStderr(sr.error_text + "\n");
      vjob->complete(sr.ok ? 0 : 1, utf::truncateUtf8Safe(final_text, 4096, ""));
    }

    emitEv("tool-workflow/run-end", {
        {"stopReason", sr.ok ? "completed" : "failed"},
        {"durationMs", elapsed_ms},
        {"agentCalls", sr.agent_calls},
    });

    nlohmann::json meta = {
        {"cardType", "workflow"},
        {"runId", run_id},
        {"description", desc},
        {"ok", sr.ok},
        {"durationMs", elapsed_ms},
        {"phases", phase_titles},
        {"agentCalls", sr.agent_calls},
    };
    return {final_text, !sr.ok, std::move(meta)};
  }

  agent::ToolResult launchBackgroundScript(const std::string& run_id,
                                           const std::string& desc,
                                           std::string script,
                                           nlohmann::json wf_args,
                                           int64_t timeout_ms,
                                           const agent::ToolExecutionContext& ctx) {
    auto [job_id, handle] = BackgroundJobManager::shared().createVirtualJob(
        ctx.session_id, "workflow: " + desc, desc, ctx.workspace_root);
    // 剥离依赖 executeToolBatch 栈帧的短生命周期回调，并切换至值捕获的后台守卫通道（杜绝 UAF 且完整保留拦截与审批门禁）
    agent::ToolExecutionContext bg_ctx = ctx;
    bg_ctx.stop = handle->stopToken();
    bg_ctx.emit_session_event = nullptr;
    bg_ctx.invoke_guarded_subcall = std::move(bg_ctx.invoke_background_guarded_subcall);
    bg_ctx.invoke_background_guarded_subcall = nullptr;

    auto self = shared_from_this();
    {
      std::scoped_lock lk(bg_mu_);
      ++active_bg_;
    }
    std::thread([self, run_id, desc, script = std::move(script), wf_args = std::move(wf_args),
                 timeout_ms, bg_ctx = std::move(bg_ctx), handle = std::move(handle)]() mutable {
      struct BgDoneGuard {
        std::shared_ptr<ScriptableWorkflowTool> owner;
        ~BgDoneGuard() {
          {
            std::scoped_lock lk(owner->bg_mu_);
            if (owner->active_bg_ > 0) --owner->active_bg_;
          }
          owner->bg_cv_.notify_all();
        }
      } guard{self};
      (void)self->runScriptSync(run_id, desc, script, wf_args, timeout_ms, bg_ctx, handle, handle->stopToken());
    }).detach();

    nlohmann::json meta = {
        {"cardType", "workflow"},
        {"runId", run_id},
        {"jobId", job_id},
        {"background", true},
        {"description", desc},
    };
    return {"Started background workflow '" + desc + "' (job_id: " + job_id + ", run_id: " + run_id +
                "). Use job_output or list_jobs to monitor progress.",
            false, std::move(meta)};
  }

  agent::ToolRegistry* registry_ = nullptr;
  std::shared_ptr<agent::IExecutionWorld> default_world_;
  std::atomic<uint64_t> next_run_id_{1};
  std::mutex bg_mu_;
  std::condition_variable bg_cv_;
  size_t active_bg_ = 0;
};

}  // namespace

std::shared_ptr<agent::ITool> makeWorkflowTool(agent::ToolRegistry* registry,
                                               std::shared_ptr<agent::IExecutionWorld> default_world) {
  return std::make_shared<ScriptableWorkflowTool>(registry, std::move(default_world));
}

}  // namespace dsh::exec::detail
