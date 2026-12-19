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

namespace dsh::plugin {

namespace {

// 热更新共享配置槽：修改子智能体设置时原地生效，不中断运行中的子智能体或 LSP 会话
class SubagentLiveState {
public:
  explicit SubagentLiveState(SubagentMountConfig initial) : cfg_(std::move(initial)) {}

  void update(SubagentMountConfig next) {
    std::scoped_lock lk(mu_);
    cfg_ = std::move(next);
  }

  SubagentMountConfig snapshot() const {
    std::scoped_lock lk(mu_);
    return cfg_;
  }

  int maxDepth() const {
    std::scoped_lock lk(mu_);
    return cfg_.max_depth;
  }

  size_t maxActive() const {
    std::scoped_lock lk(mu_);
    return std::max<size_t>(1, cfg_.max_active);
  }

private:
  mutable std::mutex mu_;
  SubagentMountConfig cfg_;
};

std::mutex g_live_subagent_mu;
std::shared_ptr<SubagentLiveState> g_live_subagent_state;

// 校验子智能体命名规范：[a-z][a-z0-9-]{0,31} 且保留名 "lead" 不可用
bool isValidSubagentName(std::string_view name) noexcept {
  if (name.empty() || name.size() > 32 || name == "lead") return false;
  const auto first = static_cast<unsigned char>(name[0]);
  if (first < 'a' || first > 'z') return false;
  for (size_t i = 1; i < name.size(); ++i) {
    const auto c = static_cast<unsigned char>(name[i]);
    const bool ok = (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-';
    if (!ok) return false;
  }
  return true;
}

class SpawnOrForkSubagentTool final : public agent::ITool {
public:
  SpawnOrForkSubagentTool(std::shared_ptr<agent::SessionManager> smgr,
                          std::shared_ptr<agent::AsyncAgentRegistry> async_reg,
                          std::shared_ptr<SubagentLiveState> state,
                          bool fork_mode)
      : smgr_(std::move(smgr)),
        async_reg_(std::move(async_reg)),
        state_(std::move(state)),
        fork_mode_(fork_mode) {}

  llm::ToolSchema schema() const override {
    // 对齐上游 tool-subagent：模型可见参数按 provider 能力与 host 模型选择设置门控；fork 不继承任何模型/预设覆盖
    const SubagentMountConfig cfg = state_ ? state_->snapshot() : SubagentMountConfig{};
    const auto external_providers = agent::ExternalSubagentProviderRegistry::instance().list();
    std::string external_ids;
    for (const auto& ep : external_providers) {
      if (!external_ids.empty()) external_ids += ", ";
      external_ids += ep.id;
    }
    nlohmann::json props = {
        {"description", {{"type", "string"},
                         {"description", "A short (3-5 word) description of the delegated task, for display. Use the language of the user's current request."}}},
        {"prompt", {{"type", "string"},
                     {"description", fork_mode_
                                         ? "The task for the subagent. It already sees this conversation's completed turns, so build on them freely and state only what is new."
                                         : "The complete, self-contained task for the subagent. It does not share this conversation's context, so include everything it needs."}}},
        {"name", {{"type", "string"},
                   {"description", "Optional short name for the subagent, unique among the subagents you create: lower-case letters, digits, and hyphens, starting with a letter, at most 32 characters; lead is reserved for the root agent. Omitted names default to agent-1, agent-2, and so on."}}},
    };
    if (!fork_mode_) {
      // 只暴露可实际应用的预设 ID：legacy agent_type 别名与不存在/损坏的预设不能作为可选 enum。
      std::vector<std::string> exposed_presets;
      for (const auto& id : cfg.allowed_agent_presets) {
        if (id == "subagent" || id == "general-purpose") continue;
        auto found = agent::AgentPresetRegistry::shared().find(id);
        if (found.has_value() && !found->isBroken()) exposed_presets.push_back(id);
      }
      if (!exposed_presets.empty()) {
        props["agent_preset"] = {
            {"type", "string"},
            {"enum", exposed_presets},
            {"description", "Agent preset for this child. Must be one of the configured allowed presets; omit to inherit the parent preset."},
        };
      }
      if (cfg.allow_model_selection) {
        props["provider"] = {{"type", "string"},
                             {"description", "LLM provider id paired with model for a local child, or an installed external one-shot provider (" +
                                                 (external_ids.empty() ? std::string("none currently installed") : external_ids) +
                                                 "). External runs are not continuable."}};
        props["model"] = {{"type", "string"},
                          {"description", "Model id within a local LLM provider (or an optional native model override for an external provider); omit for the default."}};
        props["reasoning_effort"] = {{"type", "string"},
                                      {"description", "Reasoning effort id; requires provider and model. Omit to use that model's default effort."}};
      } else if (!external_providers.empty()) {
        props["provider"] = {{"type", "string"},
                             {"description", "Optional installed external one-shot provider (" + external_ids +
                                                 "). External runs are not continuable; omit to delegate a normal local child agent."}};
      }
    }
    const std::string tool_desc = fork_mode_
        ? "Delegate a task to a subagent that inherits this conversation: a child agent seeded with all completed turns so far (it does not see the current in-flight turn). Use this when the subtask builds on this conversation's context - a follow-up analysis, a review, a continuation - without consuming this conversation's context for the work itself. You receive its result, not its intermediate steps. This tool starts an independently managed subagent and immediately returns its name. If you are still online when it finishes, the runtime automatically delivers its completion notice. The notice includes the final answer unless the child sent you a message just before finishing. Use send_message to steer it while running or continue its conversation after it finishes."
        : "Delegate a self-contained task to a subagent (a separate agent that works in its own context) to offload focused, independent work - research, a scoped implementation, an analysis - so it does not consume this conversation's context. The subagent returns its result, not its intermediate steps. This tool starts an independently managed subagent and immediately returns its name. If you are still online when it finishes, the runtime automatically delivers its completion notice. The notice includes the final answer unless the child sent you a message just before finishing. Use send_message to steer it while running or continue its conversation after it finishes.";
    std::string effective_desc = tool_desc;
    if (!fork_mode_ && !external_ids.empty()) {
      effective_desc += " Installed external one-shot providers: " + external_ids +
                        ". Set provider to use one; external runs do not create a local child session, cannot be continued with send_message, and deliver their result only through the settlement notice.";
    }
    if (fork_mode_) {
      return {
          "subagent_fork",
          effective_desc,
          {{"type", "object"}, {"properties", std::move(props)}, {"required", nlohmann::json::array({"description", "prompt"})}},
      };
    }
    return {
        "subagent",
        effective_desc,
        {{"type", "object"}, {"properties", std::move(props)}, {"required", nlohmann::json::array({"description", "prompt"})}},
    };
  }

  nlohmann::json outputSchema() const override {
    return {
        {"type", "object"},
        {"additionalProperties", false},
        {"properties", {
            {"kind", {{"const", "activation"}}},
            {"name", {{"type", "string"}}},
        }},
        {"required", nlohmann::json::array({"kind", "name"})},
    };
  }

  bool isConcurrencySafe(const nlohmann::json&) const noexcept override { return true; }
  bool spawnsNestedTurn() const noexcept override { return true; }
  int64_t defaultTimeoutMs() const noexcept override { return 600'000; }
  bool isEnabled(const agent::ToolActivationContext&) const noexcept override { return true; }

  std::string promptGuidance() const override {
    if (fork_mode_ || !state_) return {};
    const size_t limit = state_->maxActive();
    return "Start independent delegations with subagent or subagent_fork together in one assistant message and continue useful work while they run. The concurrency limit of all the subagents is " +
           std::to_string(limit) +
           ". When only waiting for their results remains, end your turn instead of sleeping or polling; the next result starts a new turn. Collect the subagent results required to complete the task before giving the user a final answer.\n\n"
           "Bash, formatters, code generators, and scripts can overwrite concurrent edits without conflict detection; coordinate their changes explicitly. The agent integrating the work must review the final diff and run relevant tests.";
  }

  agent::ToolPresentation presentCall(const nlohmann::json& args, std::string_view) const override {
    std::string label = args.value(
        "description", args.value("name", std::string{fork_mode_ ? "Forked Agent" : "Subagent"}));
    return {"generic", (fork_mode_ ? "分叉子代理 · " : "委派子代理 · ") + label,
            utf::truncateUtf8Safe(args.value("prompt", std::string{}), 80, "…"), {}};
  }

  agent::ToolResult execute(const nlohmann::json& args, const agent::ToolExecutionContext& ctx) override {
    const SubagentMountConfig cfg = state_ ? state_->snapshot() : SubagentMountConfig{};
    if (cfg.max_depth <= 0) {
      return {"SUBAGENT_DISABLED: Subagents are disabled (max_depth = 0)", true};
    }
    const std::string prompt = args.value("prompt", std::string{});
    if (prompt.empty()) return {"Missing required 'prompt' argument", true};
    auto smgr = smgr_.lock();
    if (!smgr || !async_reg_) return {"Subagent runtime unavailable", true};

    auto parent_loop = smgr->findLiveSession(ctx.session_id);
    if (!parent_loop) return {"Parent session is not live-attached", true};

    const int cur_depth = std::max(ctx.delegation_depth, parent_loop->sessionHeader().delegation_depth);
    if (cur_depth >= cfg.max_depth) {
      return {"MAX_SUBAGENT_DEPTH: Delegation depth limit reached (current=" + std::to_string(cur_depth) +
                  ", max_depth=" + std::to_string(cfg.max_depth) +
                  "). Carry out this work directly without spawning further subagents.",
              true};
    }

    if (fork_mode_) {
      const bool has_prov = args.contains("provider") && args["provider"].is_string() && !args["provider"].get<std::string>().empty();
      const bool has_mod = args.contains("model") && args["model"].is_string() && !args["model"].get<std::string>().empty();
      const bool has_eff = args.contains("reasoning_effort") && args["reasoning_effort"].is_string() && !args["reasoning_effort"].get<std::string>().empty();
      const bool has_preset = args.contains("agent_preset") && args["agent_preset"].is_string() && !args["agent_preset"].get<std::string>().empty();
      if (has_prov || has_mod || has_eff) {
        return {"FORK_MODEL_OVERRIDE_FORBIDDEN: subagent_fork inherits the parent model route for KV-cache reuse; use 'subagent' to select another model.", true};
      }
      if (has_preset) {
        return {"FORK_AGENT_PRESET_FORBIDDEN: subagent_fork inherits the parent preset composition without overrides.", true};
      }
    }

    std::string req_name;
    if (args.contains("name") && args["name"].is_string()) {
      req_name = args["name"].get<std::string>();
      if (!req_name.empty() && !isValidSubagentName(req_name)) {
        return {"INVALID_SUBAGENT_NAME: 'name' must match [a-z][a-z0-9-]{0,31} and cannot be 'lead'", true};
      }
    }
    const bool explicit_name = !req_name.empty();

    std::string root_id = smgr->resolveRootSessionId(ctx.session_id);
    if (root_id.empty()) root_id = ctx.session_id;
    // 模型可见委派一律为激活式；仅内部调用方（workflow 同步取回最终文本）可显式请求等待到结算
    const bool internal_sync = args.value("__dsh_internal_sync", false);
    const size_t max_active = std::max<size_t>(1, cfg.max_active);

    // 前台与后台统一原子预占并发名额与唯一兄弟名称，消除并行委派竞态冲突
    struct SpawnReservationGuard {
      std::shared_ptr<agent::AsyncAgentRegistry> reg;
      std::string root_id;
      std::string parent_id;
      std::string name;
      bool slot_active = false;
      bool name_active = false;
      ~SpawnReservationGuard() {
        if (name_active && reg) reg->releaseReservedMemberName(parent_id, name);
        if (slot_active && reg) reg->releaseActiveSlot(root_id);
      }
    } slot_guard{async_reg_, root_id, ctx.session_id, {}, false, false};

    if (!async_reg_->tryAcquireActiveSlot(root_id, max_active)) {
      return {"MAX_ACTIVE_SUBAGENTS: Active subagent limit (" + std::to_string(max_active) +
                  ") reached for this session. Wait for running subagents before spawning more.",
              true};
    }
    slot_guard.slot_active = true;

    auto reserved_name = async_reg_->reserveUniqueMemberName(ctx.session_id, req_name);
    if (!reserved_name) {
      return {reserved_name.error().code + ": " + reserved_name.error().message, true};
    }
    req_name = std::move(*reserved_name);
    slot_guard.name = req_name;
    slot_guard.name_active = true;

    // 统一入口按已安装 external provider 选择：不创建本地子会话，仅登记 external 目录项并异步运行
    if (!fork_mode_) {
      std::string requested_provider;
      if (args.contains("provider") && args["provider"].is_string()) {
        requested_provider = args["provider"].get<std::string>();
      }
      auto external_spec = agent::ExternalSubagentProviderRegistry::instance().find(requested_provider);
      if (external_spec.has_value()) {
        if (args.contains("agent_preset") && args["agent_preset"].is_string() &&
            !args["agent_preset"].get<std::string>().empty()) {
          return {"EXTERNAL_PRESET_UNSUPPORTED: an external provider owns its own agent preset; omit agent_preset.", true};
        }
        if (args.contains("reasoning_effort") && args["reasoning_effort"].is_string() &&
            !args["reasoning_effort"].get<std::string>().empty()) {
          return {"EXTERNAL_REASONING_UNSUPPORTED: configure reasoning settings in the external provider plugin instead.", true};
        }
        const std::string ext_model = args.value("model", std::string{});
        const std::string desc_label = args.value("description", std::string{});
        const std::string label = !desc_label.empty() ? desc_label
                                                       : (explicit_name ? req_name : std::string{"External Subagent"});
        auto started = async_reg_->startExternal(
            ctx.session_id, root_id, label, req_name, external_spec->id, prompt, ext_model, parent_loop,
            ctx.workspace_root, ctx.dsh_home, ctx.call_id, root_id);
        if (!started) {
          return {started.error().code + ": " + started.error().message, true};
        }
        slot_guard.slot_active = false;
        slot_guard.name_active = false;
        const auto& view = started.value();
        nlohmann::json meta = {
            {"cardType", "subagent"},
            {"agentId", view.agent_id},
            {"name", view.full_path},
            {"childSessionId", view.child_session_id},
            {"role", view.role},
            {"provider", external_spec->id},
            {"external", true},
            {"continuable", false},
            {"background", true},
        };
        agent::ToolResult tr{
            "Started external " + external_spec->display_name + " subagent " + view.full_path +
                " (agent_id=" + view.agent_id +
                "). It is one-shot and cannot be continued with send_message; its result will be delivered automatically when it finishes.",
            false, std::move(meta)};
        if (ctx.for_program) tr.program_value = nlohmann::json{{"kind", "activation"}, {"name", view.full_path}};
        return tr;
      }
      if (!requested_provider.empty() && !cfg.allow_model_selection &&
          (requested_provider == "codex" || requested_provider == "claude-code")) {
        return {"EXTERNAL_PROVIDER_UNAVAILABLE: external provider '" + requested_provider +
                    "' is not installed. Enable its subagent plugin in settings and retry.",
                true};
      }
    }

    agent::SubagentCoordinator coord(smgr, cfg.max_depth);
    agent::AgentOptions child_opts = parent_loop->options();
    child_opts.workspace_root = ctx.workspace_root;
    // 委派子代理沿用父会话的权限/沙箱边界（上游 captureDelegatedPolicyOverrides），不再支持模型私有 read_only 开关
    child_opts.plan_mode = ctx.plan_mode;
    // 委派子智能体审批策略固定为 never 并禁用不可见交互门控，避免后台弹出阻塞审批
    child_opts.approval_policy = "never";
    child_opts.pin_approval_never = true;
    child_opts.interaction_gate = nullptr;

    // 校验并应用子智能体模型选择：仅在调用方显式指定路由时校验白名单；未指定时按 default_model 或父路由继承
    bool route_changed = false;
    bool used_default_model = false;
    std::string requested_preset;
    if (!fork_mode_) {
      std::string req_prov = (args.contains("provider") && args["provider"].is_string()) ? args["provider"].get<std::string>() : std::string{};
      std::string req_mod = (args.contains("model") && args["model"].is_string()) ? args["model"].get<std::string>() : std::string{};
      std::string req_effort;
      if (args.contains("reasoning_effort") && !args["reasoning_effort"].is_null()) {
        if (!args["reasoning_effort"].is_string()) {
          return {"INVALID_ARGUMENTS: 'reasoning_effort' must be a string", true};
        }
        req_effort = args["reasoning_effort"].get<std::string>();
      }
      if (!req_effort.empty()) {
        if (req_prov.empty() || req_mod.empty()) {
          return {"INVALID_ARGUMENTS: 'reasoning_effort' requires both 'provider' and 'model'; supply both or omit all three fields.",
                  true};
        }
        if (req_effort != "off" && req_effort != "low" && req_effort != "medium" &&
            req_effort != "high" && req_effort != "max") {
          return {"INVALID_ARGUMENTS: Unsupported 'reasoning_effort' value '" + req_effort + "'", true};
        }
      }

      auto checkAllowlist = [&](const std::string& combined) -> std::optional<std::string> {
        if (cfg.allowed_models.empty()) {
          return std::string("INVALID_MODEL_SELECTION_SETTINGS: Enabled subagent model selection requires at least one allowed model.");
        }
        if (std::find(cfg.allowed_models.begin(), cfg.allowed_models.end(), combined) == cfg.allowed_models.end()) {
          return "MODEL_ROUTE_NOT_ALLOWED: Model '" + combined +
                 "' is not in the allowed subagent models list. Call `list_subagent_models` to inspect authorized routes.";
        }
        return std::nullopt;
      };

      const bool explicit_route = !req_prov.empty() || !req_mod.empty();
      if (explicit_route) {
        if (req_prov.empty() || req_mod.empty()) {
          return {"INVALID_MODEL_FORMAT: Both 'provider' and 'model' are required", true};
        }
        const std::string combined = req_prov + "/" + req_mod;
        const bool same_route =
            (req_prov == child_opts.selection.provider && req_mod == child_opts.selection.model);
        if (cfg.allow_model_selection) {
          if (auto err = checkAllowlist(combined)) return {*err, true};
        } else if (!internal_sync) {
          return {"MODEL_SELECTION_DISABLED: Subagent model selection is disabled in settings.", true};
        }
        route_changed = !same_route;
        child_opts.selection.provider = req_prov;
        child_opts.selection.model = req_mod;
      } else {
        std::string eff_prov = child_opts.selection.provider;
        std::string eff_mod = child_opts.selection.model;
        if (!cfg.default_model.empty()) {
          const size_t slash = cfg.default_model.find('/');
          if (slash != std::string::npos && slash > 0 && slash + 1 < cfg.default_model.size()) {
            eff_prov = cfg.default_model.substr(0, slash);
            eff_mod = cfg.default_model.substr(slash + 1);
            used_default_model = true;
          }
        }
        if (eff_prov != child_opts.selection.provider || eff_mod != child_opts.selection.model) {
          route_changed = true;
          child_opts.selection.provider = eff_prov;
          child_opts.selection.model = eff_mod;
        }
      }

      std::string req_preset = args.value("agent_preset", args.value("agent_type", std::string{}));
      // 显式选择优先；缺省用本地 spawn 的配置默认；都没有则沿用父预设（不修改 child_opts.preset）。
      // 配置默认不在 allowed 列表内属于配置错误（对齐上游加载期拒绝），无论本次是否显式传入都先报错。
      if (!cfg.default_agent_preset.empty() && !cfg.allowed_agent_presets.empty() &&
          std::find(cfg.allowed_agent_presets.begin(), cfg.allowed_agent_presets.end(),
                    cfg.default_agent_preset) == cfg.allowed_agent_presets.end()) {
        return {"INVALID_AGENT_PRESET_SETTINGS: default_agent_preset '" + cfg.default_agent_preset +
                    "' must be included in allowed_agent_presets",
                true};
      }
      if (req_preset.empty() && !cfg.default_agent_preset.empty()) {
        req_preset = cfg.default_agent_preset;
      }
      requested_preset = req_preset;
      if (!req_preset.empty() && !cfg.allowed_agent_presets.empty() &&
          std::find(cfg.allowed_agent_presets.begin(), cfg.allowed_agent_presets.end(), req_preset) ==
              cfg.allowed_agent_presets.end()) {
        std::string choices;
        for (const auto& p : cfg.allowed_agent_presets) {
          if (!choices.empty()) choices += ", ";
          choices += p;
        }
        return {"PRESET_NOT_ALLOWED: agent_preset must be one of: " + choices, true};
      }
      if (!req_preset.empty() && req_preset != "subagent" && req_preset != "general-purpose") {
        auto found = agent::AgentPresetRegistry::shared().find(req_preset);
        if (!found.has_value() || found->isBroken()) {
          return {"PRESET_NOT_ALLOWED: Unknown or broken agent_preset '" + req_preset + "'", true};
        }
        child_opts.preset = found->id;
      }
      if (!req_effort.empty()) {
        child_opts.selection.reasoning_effort = req_effort;
      } else if (route_changed || explicit_route || used_default_model) {
        // 显式选择模型、启用设置默认路由或切换路由但未指定 reasoning_effort 时，清除父路由推理等级避免跨模型不兼容
        child_opts.selection.reasoning_effort.clear();
      }
    }

    const std::string desc_label = args.value("description", std::string{});
    const std::string fallback_role = !desc_label.empty()
                                          ? desc_label
                                          : (explicit_name ? req_name : std::string{fork_mode_ ? "Forked Subagent" : "Subagent"});
    const std::string role = fallback_role;
    // 保持 system_prompt 与父会话/预设按字节一致以共享前缀 KV Cache，
    // 将子智能体角色与委派约束放入 runtime-context（user 侧）而非拼接到 system_prompt 首部
    child_opts.subagent_role = role;
    if (!fork_mode_) {
      const auto resolved = agent::AgentPresetRegistry::shared().resolveForSession(
          child_opts.preset, child_opts.selection.model);
      child_opts.system_prompt = resolved.system_prompt;
    }

    Result<std::shared_ptr<agent::AgentLoop>> child_res =
        Error::make(ErrorDomain::Internal, "UNSET", "Uninitialized child session result");
    if (fork_mode_) {
      auto parent_snap = parent_loop->tryEventsSnapshot();
      if (!parent_snap) return {parent_snap.error().message, true};
      child_res = coord.forkChild(parent_loop->sessionHeader(), parent_snap.value(), child_opts);
    } else {
      child_res = coord.spawnChild(parent_loop->sessionHeader(), child_opts);
    }
    if (!child_res) return {child_res.error().message, true};

    auto child = std::move(child_res).value();  // 移走 Result 内唯一副本，避免后续 releaseSettledSubagent 因多余强引用失效
    // 持久化委派审批策略到子会话日志，确保冷重载后依然保持非交互确定性拒绝
    child->setApprovalPolicy("never");

    // 1) 在子会话内持久化标准 subagent/descriptor(v3 闭集字段)
    const std::string sub_label = !role.empty() ? role : (fork_mode_ ? "Forked Subagent" : "Subagent");
    (void)child->appendDomainEvent("subagent/descriptor", {
        {"version", 3},
        {"mode", "continuable"},
        {"provider", fork_mode_ ? "fork" : "spawn"},
        {"label", sub_label},
    });
    // 对齐上游 manager.ts：创建即落盘模型选择，冷恢复/后续轮次按子日志重建同一路由
    (void)child->appendDomainEvent("model/selection", {
        {"provider", child_opts.selection.provider},
        {"model", child_opts.selection.model},
        {"reasoningEffort",
         child_opts.selection.reasoning_effort.empty() ? nlohmann::json(nullptr)
                                                       : nlohmann::json(child_opts.selection.reasoning_effort)},
    });
    if (!fork_mode_ && !requested_preset.empty() && requested_preset != "subagent" && requested_preset != "general-purpose") {
      (void)child->appendDomainEvent("agent-preset/selected", {{"agentPreset", child_opts.preset}});
    }

    // 2) 在父会话内持久化标准 subagent/catalog(v3 闭集：name 需满足 /^[a-z][a-z0-9-]{0,31}$/ 且不为 "lead"、同父唯一)
    auto makeUniqueCatalogName = [&](std::string_view raw) -> std::string {
      std::string base;
      base.reserve(32);
      for (unsigned char c : raw) {
        if (c >= 'A' && c <= 'Z') base.push_back(static_cast<char>(c - 'A' + 'a'));
        else if ((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-') base.push_back(static_cast<char>(c));
        else if (c == '_' || c == ' ' || c == '.') base.push_back('-');
      }
      while (!base.empty() && base.front() == '-') base.erase(base.begin());
      while (!base.empty() && base.back() == '-') base.pop_back();
      if (base.empty() || base == "lead" || base.front() < 'a' || base.front() > 'z') {
        base = "agent" + (base.empty() ? std::string{} : ("-" + base));
      }
      if (base.size() > 32) base.resize(32);

      std::unordered_set<std::string> used;
      parent_loop->withEventsRead([&](const std::vector<compat::SessionEvent>& parent_evs) {
        size_t own_start = 0;
        for (size_t i = 0; i < parent_evs.size(); ++i) {
          if (parent_evs[i].type == "session/end-seed" && parent_evs[i].data.is_object() &&
              parent_evs[i].data.value("inherited", false)) {
            own_start = i + 1;
          }
        }
        for (size_t i = own_start; i < parent_evs.size(); ++i) {
          if (parent_evs[i].type == "subagent/catalog" && parent_evs[i].data.is_object()) {
            const std::string n = parent_evs[i].data.value("name", std::string{});
            if (!n.empty()) used.insert(n);
          }
        }
      });
      if (!used.contains(base)) return base;
      for (int k = 2; k < 1000; ++k) {
        const std::string suf = "-" + std::to_string(k);
        std::string cand = base.substr(0, std::min<size_t>(base.size(), 32 - suf.size())) + suf;
        if (!used.contains(cand)) return cand;
      }
      return "agent-" + crypto::randomUuidV4().substr(0, 8);
    };
    const std::string catalog_name = makeUniqueCatalogName(req_name.empty() ? sub_label : req_name);
    (void)parent_loop->appendDomainEvent("subagent/catalog", {
        {"version", 3},
        {"childId", child->sessionId()},
        {"childCreatedAt", std::max<int64_t>(0, child->sessionHeader().created_at_ms)},
        {"name", catalog_name},
        {"mode", "continuable"},
        {"label", sub_label},
    });

    if (!internal_sync) {
      const std::string aid = async_reg_->startBackground(
          ctx.session_id, role, fork_mode_, child, parent_loop, prompt, req_name, ctx.call_id, root_id);
      slot_guard.slot_active = false;
      slot_guard.name_active = false;
      const std::string full_name = async_reg_->memberNameOf(root_id, child->sessionId());
      nlohmann::json meta = {
          {"cardType", "subagent"},
          {"agentId", aid},
          {"name", full_name},
          {"childSessionId", child->sessionId()},
          {"role", role},
          {"forked", fork_mode_},
          {"agentPreset", child_opts.preset},
          {"background", true},
      };
      agent::ToolResult tr{
          "Started subagent " + full_name + " (agent_id=" + aid +
              "). Its result will be delivered automatically when it finishes.",
          false, std::move(meta)};
      if (ctx.for_program) {
        tr.program_value = nlohmann::json{{"kind", "activation"}, {"name", full_name}};
      }
      return tr;
    }

    child->enqueueMessage(prompt);
    auto run_res = child->runPendingTurns(ctx.stop);
    if (!run_res) {
      return {"Subagent failed: " + run_res.error().message, true,
              nlohmann::json{{"cardType", "subagent"},
                             {"childSessionId", child->sessionId()},
                             {"name", catalog_name},
                             {"role", role},
                             {"agentPreset", child_opts.preset},
                             {"background", false}}};
    }

    std::string final_reply;
    const auto msgs = child->deriveMessagesSnapshot();
    for (auto it = msgs.rbegin(); it != msgs.rend(); ++it) {
      if (it->role == llm::Message::Role::Assistant) {
        for (const auto& blk : it->content) {
          if (blk.type == llm::ContentBlock::Type::Text && !blk.text.empty()) {
            if (!final_reply.empty()) final_reply += "\n";
            final_reply += blk.text;
          }
        }
        if (!final_reply.empty()) break;
      }
    }
    if (final_reply.empty()) final_reply = "(subagent completed with empty text output)";

    const std::string child_sid = child->sessionId();
    const std::string aid = async_reg_->registerCompleted(
        ctx.session_id, role, fork_mode_, child, final_reply, catalog_name);
    slot_guard.name_active = false;
    const std::string full_name = async_reg_->memberNameOf(root_id, child->sessionId());
    nlohmann::json meta = {
        {"cardType", "subagent"},
        {"agentId", aid},
        {"name", full_name},
        {"childSessionId", child_sid},
        {"role", role},
        {"forked", fork_mode_},
        {"agentPreset", child_opts.preset},
        {"depth", parent_loop->sessionHeader().delegation_depth + 1},
    };
    // 内部同步委派也属于已结算子会话：释放本地 loop 引用并按 SessionManager 唯一持有条件立即摘除
    if (auto sm = smgr_.lock()) {
      agent::AgentLoop* settled = child.get();
      child.reset();
      if (settled) sm->releaseSettledSubagent(child_sid, settled);
    }
    agent::ToolResult tr{"[agent_id: " + aid + ", name: " + full_name + "]\n" + final_reply, false, std::move(meta)};
    if (ctx.for_program) {
      tr.program_value = nlohmann::json{{"kind", "result"}, {"name", full_name}, {"output", final_reply}};
    }
    return tr;
  }

private:
  std::weak_ptr<agent::SessionManager> smgr_;
  std::shared_ptr<agent::AsyncAgentRegistry> async_reg_;
  std::shared_ptr<SubagentLiveState> state_;
  bool fork_mode_ = false;
};

class ListAgentsTool final : public agent::ITool {
public:
  ListAgentsTool(std::shared_ptr<agent::SessionManager> smgr,
                 std::shared_ptr<agent::AsyncAgentRegistry> reg,
                 std::shared_ptr<SubagentLiveState> state)
      : smgr_(std::move(smgr)), reg_(std::move(reg)), state_(std::move(state)) {}

  llm::ToolSchema schema() const override {
    return {
        "list_agents",
        "List the collaboration tree ('lead' root and all subagents) plus active subagent capacity.",
        {{"type", "object"}, {"properties", nlohmann::json::object()}},
    };
  }
  nlohmann::json outputSchema() const override {
    return {
        {"type", "object"},
        {"additionalProperties", false},
        {"properties", {
            {"running", {{"type", "integer"}}},
            {"limit", {{"type", "integer"}}},
            {"agents", {{"type", "array"},
                        {"items", {{"type", "object"},
                                   {"additionalProperties", false},
                                   {"properties", {
                                       {"name", {{"type", "string"}}},
                                       {"status", {{"type", "string"},
                                                   {"enum", nlohmann::json::array({"running", "inactive", "corrupt", "unsupported", "unavailable"})}}},
                                       {"description", {{"type", "string"}}},
                                   }},
                                   {"required", nlohmann::json::array({"name", "status"})}}}}},
        }},
        {"required", nlohmann::json::array({"running", "limit", "agents"})},
    };
  }
  bool isConcurrencySafe(const nlohmann::json&) const noexcept override { return true; }
  bool isEnabled(const agent::ToolActivationContext& act) const noexcept override {
    return act.delegation_depth <= std::max(0, state_ ? state_->maxDepth() : 1);
  }
  agent::ToolResult execute(const nlohmann::json&, const agent::ToolExecutionContext& ctx) override {
    auto smgr = smgr_.lock();
    std::string root_id = smgr ? smgr->resolveRootSessionId(ctx.session_id) : std::string{};
    if (root_id.empty()) root_id = ctx.session_id;

    const auto list = reg_->listTreeForRoot(root_id);
    const size_t active_cnt = reg_->countActiveInTree(root_id);
    const size_t limit = state_ ? state_->maxActive() : 8;
    auto lead_loop = smgr ? smgr->findLiveSession(root_id) : nullptr;
    const bool lead_running =
        (root_id == ctx.session_id) || (lead_loop && lead_loop->status() == agent::AgentStatus::Running);

    std::ostringstream ss;
    ss << "Subagent capacity: running=" << active_cnt << ", limit=" << limit << "\n";
    ss << "lead [" << (lead_running ? "running" : "inactive") << "] — root agent\n";
    nlohmann::json agents_arr = nlohmann::json::array();
    if (ctx.for_program) {
      agents_arr.push_back({{"name", "lead"}, {"status", lead_running ? "running" : "inactive"}, {"description", "root agent"}});
    }
    size_t listed_count = 0;
    for (const auto& a : list) {
      const std::string name = a.full_path.empty() ? a.agent_id : a.full_path;
      if (!a.diagnostic.empty()) {
        // 目录/日志不可读的分支保留为诊断行，模型仍可看到该成员名称与原因
        ++listed_count;
        ss << name << " [" << a.diagnostic << "]\n";
        if (ctx.for_program) {
          agents_arr.push_back(nlohmann::json{{"name", name}, {"status", a.diagnostic}});
        }
        continue;
      }
      // 上游只列 continuable；external/one-shot 不可 send_message，不进入模型可选列表（仍可被 interrupt_agent 寻址）
      if (!a.mode.empty() && a.mode != "continuable") continue;
      ++listed_count;
      ss << name << " [" << (a.running ? "running" : "inactive") << "]";
      if (!a.role.empty()) ss << " — " << a.role;
      ss << "\n";
      if (ctx.for_program) {
        nlohmann::json row = {
            {"name", name},
            {"status", a.running ? "running" : "inactive"},
        };
        if (!a.role.empty()) row["description"] = a.role;
        agents_arr.push_back(std::move(row));
      }
    }
    agent::ToolResult tr{ss.str(), false, nlohmann::json{{"count", listed_count}, {"running", active_cnt}, {"limit", limit}}};
    if (ctx.for_program) {
      tr.program_value = nlohmann::json{
          {"running", active_cnt},
          {"limit", limit},
          {"agents", std::move(agents_arr)},
      };
    }
    return tr;
  }

private:
  std::weak_ptr<agent::SessionManager> smgr_;
  std::shared_ptr<agent::AsyncAgentRegistry> reg_;
  std::shared_ptr<SubagentLiveState> state_;
};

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

// ---- 按会话动态门控的共享团队任务板工具组（@deepseek-ai/dsh-tool-agent-team） ----

class TeamTaskCreateTool final : public agent::ITool {
public:
  explicit TeamTaskCreateTool(std::shared_ptr<agent::TeamService> svc) : svc_(std::move(svc)) {}

  llm::ToolSchema schema() const override {
    return {
        "team_task_create",
        "Create one unowned pending task on the shared Team task board.",
        {{"type", "object"},
         {"properties", {
             {"subject", {{"type", "string"}, {"description", "Concise task title."}}},
             {"description", {{"type", "string"}, {"description", "Complete task details and acceptance criteria."}}},
             {"blocked_by", {{"type", "array"}, {"items", {{"type", "string"}}}, {"description", "Task ids that must complete first."}}},
             {"write_scopes", {{"type", "array"}, {"items", {{"type", "string"}}},
                               {"description", "Advisory file or directory prefixes relative to the workspace root; no absolute paths or '..' segments. Omit or pass [] if no workspace files will be modified."}}},
         }},
         {"required", nlohmann::json::array({"subject", "description"})}},
    };
  }

  bool isEnabled(const agent::ToolActivationContext& act) const noexcept override { return act.team_mode; }
  bool isConcurrencySafe(const nlohmann::json&) const noexcept override { return false; }

  agent::ToolPresentation presentCall(const nlohmann::json& args, std::string_view) const override {
    return {"generic", "创建共享任务",
            utf::truncateUtf8Safe(args.value("subject", std::string{}), 80, "…"), {}};
  }

  agent::ToolResult execute(const nlohmann::json& args, const agent::ToolExecutionContext& ctx) override {
    if (!svc_) return {"TEAM_UNAVAILABLE: Team service not active", true};
    if (!args.contains("subject") || !args["subject"].is_string() ||
        !args.contains("description") || !args["description"].is_string()) {
      return {"TEAM_INVALID_ARGUMENT: 'subject' and 'description' strings are required", true};
    }

    agent::CreateTeamTaskRequest req;
    req.subject = args["subject"].get<std::string>();
    req.description = args["description"].get<std::string>();
    if (args.contains("blocked_by")) {
      if (!args["blocked_by"].is_array()) return {"TEAM_INVALID_ARGUMENT: 'blocked_by' must be an array", true};
      for (const auto& d : args["blocked_by"]) {
        if (!d.is_string()) return {"TEAM_INVALID_ARGUMENT: 'blocked_by' items must be strings", true};
        req.blocked_by.push_back(d.get<std::string>());
      }
    }
    if (args.contains("write_scopes")) {
      if (!args["write_scopes"].is_array()) return {"TEAM_INVALID_ARGUMENT: 'write_scopes' must be an array", true};
      for (const auto& s : args["write_scopes"]) {
        if (!s.is_string()) return {"TEAM_INVALID_ARGUMENT: 'write_scopes' items must be strings", true};
        req.write_scopes.push_back(s.get<std::string>());
      }
    }

    auto res = svc_->createTask(ctx.session_id, req, ctx.stop);
    if (!res) return {res.error().code + ": " + res.error().message, true};

    nlohmann::json val = agent::teamTaskViewToModelJson(res.value());
    agent::ToolResult out;
    out.output = val.dump();
    out.meta = val;
    if (ctx.for_program) out.program_value = val;
    return out;
  }

private:
  std::shared_ptr<agent::TeamService> svc_;
};

class TeamTaskListTool final : public agent::ITool {
public:
  TeamTaskListTool(std::shared_ptr<agent::TeamService> svc,
                   std::shared_ptr<agent::AsyncAgentRegistry> reg)
      : svc_(std::move(svc)), reg_(std::move(reg)) {}

  llm::ToolSchema schema() const override {
    return {
        "team_task_list",
        "List shared tasks, including readiness, owner, revision, blockers, and write-scope warnings.",
        {{"type", "object"},
         {"properties", {
             {"status", {{"type", "string"}, {"enum", nlohmann::json::array({"pending", "in_progress", "completed"})},
                         {"description", "Optional exact status filter."}}},
             {"owner", {{"type", "string"}, {"description", "Optional owner agent name filter; cannot be combined with unowned."}}},
             {"unowned", {{"type", "boolean"}, {"description", "Filter tasks by whether they have no owner; cannot be combined with owner."}}},
             {"ready", {{"type", "boolean"}, {"description", "Optional readiness filter."}}},
             {"cursor", {{"type", "integer"}, {"description", "Zero-based result offset. Defaults to 0."}}},
             {"limit", {{"type", "integer"}, {"description", "Number of rows, 1 through 100. Defaults to 50."}}},
         }}},
    };
  }

  bool isEnabled(const agent::ToolActivationContext& act) const noexcept override { return act.team_mode; }
  bool isConcurrencySafe(const nlohmann::json&) const noexcept override { return true; }

  agent::ToolPresentation presentCall(const nlohmann::json& args, std::string_view) const override {
    std::string sub;
    if (args.contains("status") && args["status"].is_string()) sub = args["status"].get<std::string>();
    return {"generic", "查看共享任务板", std::move(sub), {}};
  }

  agent::ToolResult execute(const nlohmann::json& args, const agent::ToolExecutionContext& ctx) override {
    if (!svc_) return {"TEAM_UNAVAILABLE: Team service not active", true};

    int64_t cursor = 0;
    int64_t limit = 50;
    if (args.contains("cursor")) {
      if (!args["cursor"].is_number_integer()) return {"INVALID_ARGS: cursor must be a non-negative safe integer", true};
      cursor = args["cursor"].get<int64_t>();
      if (cursor < 0) return {"INVALID_ARGS: cursor must be a non-negative safe integer", true};
    }
    if (args.contains("limit")) {
      if (!args["limit"].is_number_integer()) return {"INVALID_ARGS: limit must be an integer from 1 through 100", true};
      limit = args["limit"].get<int64_t>();
      if (limit < 1 || limit > 100) return {"INVALID_ARGS: limit must be an integer from 1 through 100", true};
    }

    const bool has_owner = args.contains("owner") && !args["owner"].is_null();
    const bool has_unowned = args.contains("unowned") && !args["unowned"].is_null();
    if (has_owner && has_unowned) {
      return {"INVALID_ARGS: owner and unowned filters cannot be combined", true};
    }

    std::optional<std::string> resolved_owner_id;
    std::optional<std::string> raw_owner_filter;
    if (has_owner) {
      if (!args["owner"].is_string()) return {"INVALID_ARGS: owner must be a string", true};
      const std::string owner_arg = args["owner"].get<std::string>();
      raw_owner_filter = owner_arg;
      auto root = svc_->resolveLiveRoot(ctx.session_id);
      if (!root) return {"UNAUTHORIZED: Caller has no active Team root session", true};
      if (owner_arg == "lead" || owner_arg == root->sessionId()) {
        resolved_owner_id = root->sessionId();
      } else if (reg_) {
        if (auto m = reg_->resolveMemberInTree(root->sessionId(), owner_arg)) {
          resolved_owner_id = m.value().first;
        } else if (owner_arg.find('/') != std::string::npos) {
          return {"AGENT_NAME_NOT_FOUND: Unknown agent path '" + owner_arg + "'", true};
        } else {
          resolved_owner_id = owner_arg;
        }
      } else {
        resolved_owner_id = owner_arg;
      }
    }

    auto listed = svc_->listTasks(ctx.session_id);
    if (!listed) return {listed.error().code + ": " + listed.error().message, true};

    const bool filter_status = args.contains("status") && args["status"].is_string();
    const std::string want_status = filter_status ? args["status"].get<std::string>() : std::string{};
    const bool want_unowned = has_unowned && args["unowned"].is_boolean() ? args["unowned"].get<bool>() : false;
    const bool filter_ready = args.contains("ready") && args["ready"].is_boolean();
    const bool want_ready = filter_ready ? args["ready"].get<bool>() : false;

    std::vector<agent::TeamTaskView> filtered;
    for (const auto& t : listed.value()) {
      if (filter_status && t.status != want_status) continue;
      if (resolved_owner_id.has_value()) {
        const bool id_match = t.owner_id.has_value() && (*t.owner_id == *resolved_owner_id);
        const bool name_match = raw_owner_filter.has_value() && t.owner_name.has_value() &&
                                (*t.owner_name == *raw_owner_filter);
        if (!id_match && !name_match) continue;
      }
      if (has_unowned && (t.owner_id.has_value() == want_unowned)) continue;
      if (filter_ready && t.ready != want_ready) continue;
      filtered.push_back(t);
    }

    const size_t start = std::min<size_t>(static_cast<size_t>(cursor), filtered.size());
    const size_t end = std::min<size_t>(start + static_cast<size_t>(limit), filtered.size());

    nlohmann::json arr = nlohmann::json::array();
    for (size_t i = start; i < end; ++i) {
      arr.push_back(agent::teamTaskViewToModelJson(filtered[i]));
    }
    nlohmann::json val = {{"tasks", std::move(arr)}};
    if (end < filtered.size()) {
      val["nextCursor"] = end;
    }

    agent::ToolResult out;
    out.output = val.dump();
    out.meta = {{"count", filtered.size()}};
    if (ctx.for_program) out.program_value = val;
    return out;
  }

private:
  std::shared_ptr<agent::TeamService> svc_;
  std::shared_ptr<agent::AsyncAgentRegistry> reg_;
};

class TeamTaskGetTool final : public agent::ITool {
public:
  explicit TeamTaskGetTool(std::shared_ptr<agent::TeamService> svc) : svc_(std::move(svc)) {}

  llm::ToolSchema schema() const override {
    return {
        "team_task_get",
        "Read the complete latest value of one shared task before changing or executing it.",
        {{"type", "object"},
         {"properties", {
             {"task_id", {{"type", "string"}, {"description", "Shared task id."}}},
         }},
         {"required", nlohmann::json::array({"task_id"})}},
    };
  }

  bool isEnabled(const agent::ToolActivationContext& act) const noexcept override { return act.team_mode; }
  bool isConcurrencySafe(const nlohmann::json&) const noexcept override { return true; }

  agent::ToolPresentation presentCall(const nlohmann::json& args, std::string_view) const override {
    return {"generic", "读取共享任务", args.value("task_id", std::string{}), {}};
  }

  agent::ToolResult execute(const nlohmann::json& args, const agent::ToolExecutionContext& ctx) override {
    if (!svc_) return {"TEAM_UNAVAILABLE: Team service not active", true};
    const std::string tid = args.value("task_id", std::string{});
    if (tid.empty()) return {"TEAM_INVALID_ARGUMENT: 'task_id' is required", true};

    auto res = svc_->getTask(ctx.session_id, tid);
    if (!res) return {res.error().code + ": " + res.error().message, true};

    nlohmann::json val = agent::teamTaskViewToModelJson(res.value());
    agent::ToolResult out;
    out.output = val.dump();
    out.meta = val;
    if (ctx.for_program) out.program_value = val;
    return out;
  }

private:
  std::shared_ptr<agent::TeamService> svc_;
};

class TeamTaskUpdateTool final : public agent::ITool {
public:
  explicit TeamTaskUpdateTool(std::shared_ptr<agent::TeamService> svc) : svc_(std::move(svc)) {}

  llm::ToolSchema schema() const override {
    return {
        "team_task_update",
        "Compare-and-set a shared task action using the latest revision from team_task_get or team_task_list.",
        {{"type", "object"},
         {"properties", {
             {"task_id", {{"type", "string"}, {"description", "Shared task id."}}},
             {"expected_revision", {{"type", "integer"}, {"description", "Current task revision used as the CAS precondition."}}},
             {"action", {{"type", "string"},
                         {"enum", nlohmann::json::array({"claim", "release", "edit", "set_dependencies", "complete", "reopen", "reassign", "delete"})},
                         {"description", "Task transition to apply."}}},
             {"subject", {{"type", "string"}, {"description", "Replacement title for edit."}}},
             {"description", {{"type", "string"}, {"description", "Replacement details for edit."}}},
             {"blocked_by", {{"type", "array"}, {"items", {{"type", "string"}}}, {"description", "Complete blocker list for set_dependencies."}}},
             {"write_scopes", {{"type", "array"}, {"items", {{"type", "string"}}},
                               {"description", "Replacement workspace-relative write scopes for edit. Omit to keep current scopes; [] clears them."}}},
             {"owner", {{"type", "string"}, {"description", "Agent name of the root ('lead') or any continuable descendant for root-only reassign; omit to unassign."}}},
         }},
         {"required", nlohmann::json::array({"task_id", "expected_revision", "action"})}},
    };
  }

  bool isEnabled(const agent::ToolActivationContext& act) const noexcept override { return act.team_mode; }
  bool isConcurrencySafe(const nlohmann::json&) const noexcept override { return false; }

  agent::ToolPresentation presentCall(const nlohmann::json& args, std::string_view) const override {
    const std::string act = args.value("action", std::string{"update"});
    const std::string tid = args.value("task_id", std::string{});
    std::string title = "更新共享任务";
    if (act == "claim") title = "认领共享任务";
    else if (act == "complete") title = "完成共享任务";
    else if (act == "reassign") title = "分配共享任务";
    else if (act == "release") title = "释放共享任务";
    else if (act == "reopen") title = "重开共享任务";
    else if (act == "delete") title = "删除共享任务";
    return {"generic", std::move(title), tid, {}};
  }

  agent::ToolResult execute(const nlohmann::json& args, const agent::ToolExecutionContext& ctx) override {
    if (!svc_) return {"TEAM_UNAVAILABLE: Team service not active", true};
    if (!args.contains("task_id") || !args["task_id"].is_string() ||
        !args.contains("expected_revision") || !args["expected_revision"].is_number_integer() ||
        !args.contains("action") || !args["action"].is_string()) {
      return {"TEAM_INVALID_ARGUMENT: 'task_id', integer 'expected_revision', and 'action' are required", true};
    }

    const int64_t exp_rev = args["expected_revision"].get<int64_t>();
    if (exp_rev < 1) {
      return {"TEAM_INVALID_ARGUMENT: 'expected_revision' must be a positive integer", true};
    }

    agent::UpdateTeamTaskRequest req;
    req.task_id = args["task_id"].get<std::string>();
    req.expected_revision = static_cast<uint64_t>(exp_rev);
    req.action = args["action"].get<std::string>();

    if (args.contains("subject") && !args["subject"].is_null()) {
      if (!args["subject"].is_string()) return {"TEAM_INVALID_ARGUMENT: 'subject' must be a string", true};
      req.subject = args["subject"].get<std::string>();
    }
    if (args.contains("description") && !args["description"].is_null()) {
      if (!args["description"].is_string()) return {"TEAM_INVALID_ARGUMENT: 'description' must be a string", true};
      req.description = args["description"].get<std::string>();
    }
    if (args.contains("owner") && !args["owner"].is_null()) {
      if (!args["owner"].is_string()) return {"TEAM_INVALID_ARGUMENT: 'owner' must be a string", true};
      req.owner = args["owner"].get<std::string>();
    }
    if (args.contains("blocked_by") && !args["blocked_by"].is_null()) {
      if (!args["blocked_by"].is_array()) return {"TEAM_INVALID_ARGUMENT: 'blocked_by' must be an array", true};
      std::vector<std::string> deps;
      for (const auto& d : args["blocked_by"]) {
        if (!d.is_string()) return {"TEAM_INVALID_ARGUMENT: 'blocked_by' items must be strings", true};
        deps.push_back(d.get<std::string>());
      }
      req.blocked_by = std::move(deps);
    }
    if (args.contains("write_scopes") && !args["write_scopes"].is_null()) {
      if (!args["write_scopes"].is_array()) return {"TEAM_INVALID_ARGUMENT: 'write_scopes' must be an array", true};
      std::vector<std::string> scopes;
      for (const auto& s : args["write_scopes"]) {
        if (!s.is_string()) return {"TEAM_INVALID_ARGUMENT: 'write_scopes' items must be strings", true};
        scopes.push_back(s.get<std::string>());
      }
      req.write_scopes = std::move(scopes);
    }

    auto res = svc_->updateTask(ctx.session_id, req, ctx.stop);
    if (!res) return {res.error().code + ": " + res.error().message, true};

    nlohmann::json val = agent::teamTaskViewToModelJson(res.value());
    agent::ToolResult out;
    out.output = val.dump();
    out.meta = val;
    if (ctx.for_program) out.program_value = val;
    return out;
  }

private:
  std::shared_ptr<agent::TeamService> svc_;
};

}  // namespace

void updateMountedSubagentConfig(const SubagentMountConfig& cfg) {
  std::shared_ptr<SubagentLiveState> st;
  {
    std::scoped_lock lk(g_live_subagent_mu);
    st = g_live_subagent_state;
  }
  if (st) st->update(cfg);
}

void mountMultiAgentAndGoalTools(PluginContext& ctx,
                                 std::shared_ptr<agent::AsyncAgentRegistry>& out_async_reg,
                                 std::shared_ptr<agent::TeamService>& out_team_svc,
                                 const SubagentMountConfig& cfg) {
  auto smgr = ctx.sessionManagerPtr();
  auto live_state = std::make_shared<SubagentLiveState>(cfg);
  {
    std::scoped_lock lk(g_live_subagent_mu);
    g_live_subagent_state = live_state;
  }
  ctx.defer([live_state]() {
    std::scoped_lock lk(g_live_subagent_mu);
    if (g_live_subagent_state == live_state) g_live_subagent_state.reset();
  });

  out_async_reg = std::make_shared<agent::AsyncAgentRegistry>(smgr);
  out_async_reg->setMaxActive(cfg.max_active);
  out_team_svc = std::make_shared<agent::TeamService>(
      smgr, out_async_reg, cfg.team_max_tasks, cfg.team_default_enabled);
  ctx.provideService<agent::TeamService>(out_team_svc);

  if (auto tools = ctx.toolsPtr()) {
    std::weak_ptr<agent::TeamService> weak_team = out_team_svc;
    tools->setTeamModeResolver([weak_team](std::string_view sid) {
      if (auto svc = weak_team.lock()) return svc->isEnabled(sid);
      return false;
    });
    ctx.defer([tools]() { tools->setTeamModeResolver(nullptr); });
  }

  if (cfg.team_default_enabled && smgr) {
    std::weak_ptr<agent::TeamService> weak_team = out_team_svc;
    std::weak_ptr<agent::SessionManager> weak_smgr = smgr;
    ctx.on<agent::SessionCreatedNotice>([weak_team, weak_smgr](const agent::SessionCreatedNotice& ev) {
      if (ev.is_subagent) return;
      auto svc = weak_team.lock();
      auto sm = weak_smgr.lock();
      if (!svc || !sm) return;
      if (auto loop = sm->findLiveSession(ev.session_id)) {
        (void)svc->initNewRootIfDefaultEnabled(loop);
      }
    });
  }

  // 注入协作树身份提醒 (subagent:identity) 与叶子深度封顶提醒 (tool:subagent:depth)
  std::weak_ptr<agent::SessionManager> weak_smgr = smgr;
  std::weak_ptr<agent::AsyncAgentRegistry> weak_reg = out_async_reg;
  ctx.registerBootstrapContributor(
      [weak_smgr, weak_reg](const agent::SessionRef& sref) -> std::optional<agent::SessionBootstrapItem> {
        auto sm = weak_smgr.lock();
        auto reg = weak_reg.lock();
        std::string root_id = sm ? sm->resolveRootSessionId(sref.session_id) : std::string{};
        if (sref.delegation_depth <= 0 || root_id.empty() || root_id == sref.session_id) {
          return agent::SessionBootstrapItem{
              "runtime-context",
              "subagent:identity",
              "You are the root agent. Your name is \"lead\". Subagents can reach you via `send_message(agent=\"lead\", ...)`.",
              {},
              agent::SessionBootstrapItem::Target::RuntimeContext,
              120,
              true};
        }
        std::string self_name = reg ? reg->memberNameOf(root_id, sref.session_id) : std::string("subagent");
        std::string parent_name = "lead";
        if (sm) {
          std::optional<std::string> pid;
          if (auto loop = sm->findLiveSession(sref.session_id)) pid = loop->sessionHeader().parent_session;
          else if (auto hdr = sm->findKnownHeader(sref.session_id)) pid = hdr->parent_session;
          if (pid.has_value() && !pid->empty() && *pid != root_id && reg) {
            parent_name = reg->memberNameOf(root_id, *pid);
          }
        }
        return agent::SessionBootstrapItem{
            "runtime-context",
            "subagent:identity",
            "You are a subagent delegated by agent \"" + parent_name + "\".\nYour name is \"" + self_name +
                "\".\nThe root agent of your collaboration tree is \"lead\". Focus on your delegated task and return a clear, self-contained closing report.",
            {},
            agent::SessionBootstrapItem::Target::RuntimeContext,
            120,
            true};
      });

  ctx.registerBootstrapContributor(
      [live_state](const agent::SessionRef& sref) -> std::optional<agent::SessionBootstrapItem> {
        const int max_d = live_state->maxDepth();
        if (sref.delegation_depth < max_d) return std::nullopt;
        return agent::SessionBootstrapItem{
            "runtime-context",
            "tool:subagent:depth",
            "Delegation depth for 'subagent': current " + std::to_string(sref.delegation_depth) +
                ", maximum " + std::to_string(max_d) +
                ", remaining levels 0. Do not call 'subagent' or 'subagent_fork' at this depth; carry out the work directly.",
            {},
            agent::SessionBootstrapItem::Target::RuntimeContext,
            125,
            false};
      });

  ctx.registerTool(std::make_shared<SpawnOrForkSubagentTool>(smgr, out_async_reg, live_state, false));
  if (cfg.allow_fork) {
    ctx.registerTool(std::make_shared<SpawnOrForkSubagentTool>(smgr, out_async_reg, live_state, true));
  }
  ctx.registerTool(std::make_shared<ListAgentsTool>(smgr, out_async_reg, live_state));
  ctx.registerTool(std::make_shared<WaitAgentTool>(smgr));
  ctx.registerTool(std::make_shared<SendAgentMessageTool>(smgr, out_async_reg, live_state));
  ctx.registerTool(std::make_shared<InterruptAgentTool>(smgr, out_async_reg, live_state));

  ctx.registerTool(std::make_shared<TeamTaskCreateTool>(out_team_svc));
  ctx.registerTool(std::make_shared<TeamTaskListTool>(out_team_svc, out_async_reg));
  ctx.registerTool(std::make_shared<TeamTaskGetTool>(out_team_svc));
  ctx.registerTool(std::make_shared<TeamTaskUpdateTool>(out_team_svc));
}

}  // namespace dsh::plugin
