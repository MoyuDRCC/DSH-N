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
    // 保持 Schema 静态不变以稳定命中前缀 KV Cache；仅 subagent 暴露模型路由参数
    nlohmann::json props = {
        {"description", {{"type", "string"}, {"description", "Short (3-5 word) summary of the delegated task."}}},
        {"prompt", {{"type", "string"}, {"description", fork_mode_ ? "Actionable instruction for the forked subagent." : "Clear, self-contained task specification and completion criteria."}}},
        {"name", {{"type", "string"}, {"description", "Optional unique sibling handle matching [a-z][a-z0-9-]{0,31} ('lead' is reserved; defaults to agent-1, agent-2, ...)."}}},
        {"role", {{"type", "string"}, {"description", fork_mode_ ? "Optional short role label." : "Short role title, e.g. 'Code Researcher'."}}},
        {"read_only", {{"type", "boolean"}, {"description", fork_mode_ ? "Run child in read-only plan mode." : "Restrict child to read-only exploration."}}},
        {"run_in_background", {{"type", "boolean"}, {"description", "Launch asynchronously; completion reply is delivered automatically."}}},
    };
    if (!fork_mode_) {
      props["agent_preset"] = {{"type", "string"},
                               {"description", "Optional agent preset ID for this child (omit to inherit parent preset)."}};
      props["provider"] = {{"type", "string"},
                           {"description", "Optional LLM provider ID (call list_subagent_models to inspect authorized models)."}};
      props["model"] = {{"type", "string"},
                        {"description", "Optional model ID (paired with 'provider', or combined 'provider/model')."}};
      props["reasoning_effort"] = {
          {"type", "string"},
          {"enum", nlohmann::json::array({"off", "low", "medium", "high", "max"})},
          {"description", "Optional reasoning effort override for the child session."},
      };
    }
    if (fork_mode_) {
      return {
          "subagent_fork",
          "Fork a child agent inheriting the current conversation prefix (reusing KV cache). Supports parallel calls or run_in_background.",
          {{"type", "object"}, {"properties", std::move(props)}, {"required", nlohmann::json::array({"description", "prompt"})}},
      };
    }
    return {
        "subagent",
        "Spawn an isolated child agent session (runs concurrently when called in parallel, or asynchronously with run_in_background=true).",
        {{"type", "object"}, {"properties", std::move(props)}, {"required", nlohmann::json::array({"description", "prompt"})}},
    };
  }

  nlohmann::json outputSchema() const override {
    nlohmann::json act_arm = {
        {"type", "object"},
        {"additionalProperties", false},
        {"properties", {
            {"kind", {{"const", "activation"}}},
            {"name", {{"type", "string"}}},
        }},
        {"required", nlohmann::json::array({"kind", "name"})},
    };
    nlohmann::json res_arm = {
        {"type", "object"},
        {"additionalProperties", false},
        {"properties", {
            {"kind", {{"const", "result"}}},
            {"name", {{"type", "string"}}},
            {"output", {{"type", "string"}}},
        }},
        {"required", nlohmann::json::array({"kind", "name", "output"})},
    };
    return {{"oneOf", nlohmann::json::array({std::move(act_arm), std::move(res_arm)})}};
  }

  bool isConcurrencySafe(const nlohmann::json&) const noexcept override { return true; }
  bool spawnsNestedTurn() const noexcept override { return true; }
  int64_t defaultTimeoutMs() const noexcept override { return 600'000; }
  bool isEnabled(const agent::ToolActivationContext&) const noexcept override { return true; }

  std::string promptGuidance() const override {
    if (fork_mode_ || !state_) return {};
    const size_t limit = state_->maxActive();
    return "Delegate independent research, verification, or bounded subtasks to `subagent` (or `subagent_fork` when the child needs the current conversation prefix).\n"
           "- Up to " +
           std::to_string(limit) +
           " subagents may run concurrently in the same session tree; batch independent read-only or disjoint subtasks in parallel tool calls.\n"
           "- Assign disjoint file write scopes when running mutating subagents in parallel to avoid edit conflicts.\n"
           "- Background subagents (`run_in_background=true`) deliver their closing reply automatically in a wakeup notice — avoid polling `wait_agent` unless you must block immediately.";
  }

  agent::ToolPresentation presentCall(const nlohmann::json& args, std::string_view) const override {
    std::string label = args.value(
        "role", args.value("description", args.value("name", std::string{fork_mode_ ? "Forked Agent" : "Subagent"})));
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
      if (has_prov || has_mod || has_eff) {
        return {"FORK_MODEL_OVERRIDE_FORBIDDEN: subagent_fork inherits the parent model route for KV-cache reuse; use 'subagent' to select another model.", true};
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
    const bool bg = args.value("run_in_background", false);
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

    agent::SubagentCoordinator coord(smgr, cfg.max_depth);
    agent::AgentOptions child_opts = parent_loop->options();
    child_opts.workspace_root = ctx.workspace_root;
    child_opts.plan_mode = args.value("read_only", ctx.plan_mode);
    // 委派子智能体审批策略固定为 never 并禁用不可见交互门控，避免后台弹出阻塞审批
    child_opts.approval_policy = "never";
    child_opts.interaction_gate = nullptr;

    // 校验并应用子智能体模型选择：仅在调用方显式指定路由时校验白名单；未指定时按 default_model 或父路由继承
    bool route_changed = false;
    bool used_default_model = false;
    if (!fork_mode_) {
      std::string req_prov = (args.contains("provider") && args["provider"].is_string()) ? args["provider"].get<std::string>() : std::string{};
      std::string req_mod = (args.contains("model") && args["model"].is_string()) ? args["model"].get<std::string>() : std::string{};
      if (req_prov.empty() && !req_mod.empty()) {
        const size_t slash = req_mod.find('/');
        if (slash != std::string::npos && slash > 0 && slash + 1 < req_mod.size()) {
          req_prov = req_mod.substr(0, slash);
          req_mod = req_mod.substr(slash + 1);
        }
      }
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
          return {"INVALID_MODEL_FORMAT: Both 'provider' and 'model' (or 'provider/model') are required", true};
        }
        const std::string combined = req_prov + "/" + req_mod;
        const bool same_route =
            (req_prov == child_opts.selection.provider && req_mod == child_opts.selection.model);
        if (cfg.allow_model_selection) {
          if (auto err = checkAllowlist(combined)) return {*err, true};
        } else if (!same_route) {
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
    const std::string role = args.value("role", fallback_role);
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

    auto child = child_res.value();
    // 持久化委派审批策略到子会话日志，确保冷重载后依然保持非交互确定性拒绝
    child->setApprovalPolicy("never");

    // 1) 在子会话内持久化标准 subagent/descriptor(v3 闭集字段)
    const std::string sub_label = !role.empty() ? role : (fork_mode_ ? "Forked Subagent" : "Subagent");
    (void)child->appendDomainEvent("subagent/descriptor", {
        {"version", 3},
        {"mode", "continuable"},
        {"provider", "dsh-subagent"},
        {"label", sub_label},
    });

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

    if (bg) {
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
          {"background", true},
      };
      agent::ToolResult tr{
          "Started background subagent `" + full_name + "` (agent_id=`" + aid + "`, role=" + role +
              "). Its closing message will be delivered automatically when finished.",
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

    const std::string aid = async_reg_->registerCompleted(
        ctx.session_id, role, fork_mode_, child, final_reply, catalog_name);
    slot_guard.name_active = false;
    const std::string full_name = async_reg_->memberNameOf(root_id, child->sessionId());
    nlohmann::json meta = {
        {"cardType", "subagent"},
        {"agentId", aid},
        {"name", full_name},
        {"childSessionId", child->sessionId()},
        {"role", role},
        {"forked", fork_mode_},
        {"depth", parent_loop->sessionHeader().delegation_depth + 1},
    };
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
                                                   {"enum", nlohmann::json::array({"running", "inactive", "failed"})}}},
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
    ss << "- lead [" << (lead_running ? "running" : "inactive") << "] — root agent\n";
    nlohmann::json agents_arr = nlohmann::json::array();
    if (ctx.for_program) {
      agents_arr.push_back({{"name", "lead"}, {"status", lead_running ? "running" : "inactive"}, {"description", "root agent"}});
    }
    for (const auto& a : list) {
      ss << "- " << a.full_path;
      if (a.full_path != a.agent_id) ss << " [id=" << a.agent_id << "]";
      ss << " (" << a.role << ") ["
         << (a.running ? "running" : (a.failed ? "failed" : "idle"))
         << ", turns=" << a.completed_turns << "]";
      if (!a.running && !a.last_reply.empty()) {
        ss << ": " << utf::truncateUtf8Safe(a.last_reply, 96, "…");
      }
      ss << "\n";
      if (ctx.for_program) {
        nlohmann::json row = {
            {"name", a.full_path.empty() ? a.agent_id : a.full_path},
            {"status", a.running ? "running" : (a.failed ? "failed" : "inactive")},
        };
        if (!a.role.empty()) row["description"] = a.role;
        agents_arr.push_back(std::move(row));
      }
    }
    agent::ToolResult tr{ss.str(), false, nlohmann::json{{"count", list.size()}, {"running", active_cnt}, {"limit", limit}}};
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
  WaitAgentTool(std::shared_ptr<agent::AsyncAgentRegistry> reg,
                std::shared_ptr<SubagentLiveState> state)
      : reg_(std::move(reg)), state_(std::move(state)) {}
  llm::ToolSchema schema() const override {
    return {
        "wait_agent",
        "Wait for one or more background subagents to complete and retrieve their full responses. Omit agent_ids to wait for all running child subagents.",
        {{"type", "object"},
         {"properties", {
             {"agent_ids", {{"type", "array"}, {"items", {{"type", "string"}}}}},
             {"wait_any", {{"type", "boolean"}, {"description", "Return as soon as any listed agent finishes."}}},
             {"timeout_ms", {{"type", "integer"}, {"description", "Max wait time in ms (default 120000)."}}},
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
            {"agents", {{"type", "array"},
                        {"items", {{"type", "object"},
                                   {"additionalProperties", false},
                                   {"properties", {
                                       {"name", {{"type", "string"}}},
                                       {"status", {{"type", "string"},
                                                   {"enum", nlohmann::json::array({"running", "completed", "failed"})}}},
                                       {"output", {{"type", "string"}}},
                                       {"error", {{"type", "string"}}},
                                   }},
                                   {"required", nlohmann::json::array({"name", "status"})}}}}},
        }},
        {"required", nlohmann::json::array({"timedOut", "agents"})},
    };
  }
  int64_t defaultTimeoutMs() const noexcept override { return 600'000; }
  bool isEnabled(const agent::ToolActivationContext& act) const noexcept override {
    const int max_d = state_ ? state_->maxDepth() : 1;
    return max_d > 0 && act.delegation_depth < max_d;
  }
  agent::ToolResult execute(const nlohmann::json& args, const agent::ToolExecutionContext& ctx) override {
    std::vector<std::string> ids;
    if (args.contains("agent_ids") && args["agent_ids"].is_array()) {
      for (const auto& v : args["agent_ids"]) {
        if (v.is_string()) ids.push_back(v.get<std::string>());
      }
    } else if (args.contains("agent_id") && args["agent_id"].is_string()) {
      ids.push_back(args["agent_id"].get<std::string>());
    } else if (args.contains("agent") && args["agent"].is_string()) {
      ids.push_back(args["agent"].get<std::string>());
    }
    if (ids.empty()) {
      for (const auto& a : reg_->listForParent(ctx.session_id)) {
        if (a.running) ids.push_back(a.agent_id);
      }
      if (ids.empty()) {
        agent::ToolResult tr{"(no running background subagents to wait for)", false};
        if (ctx.for_program) {
          tr.program_value = nlohmann::json{{"timedOut", false}, {"agents", nlohmann::json::array()}};
        }
        return tr;
      }
    }
    const bool wait_any = args.value("wait_any", false);
    const int64_t timeout_ms =
        std::clamp<int64_t>(args.value("timeout", args.value("timeout_ms", int64_t{120'000})), 50, 600'000);
    std::stop_source wait_stop_src;
    std::stop_callback turn_cb(ctx.stop, [&wait_stop_src]() { wait_stop_src.request_stop(); });
    std::stop_callback steer_cb(ctx.steer_stop, [&wait_stop_src]() { wait_stop_src.request_stop(); });

    auto res = reg_->waitAgents(ids, wait_any, timeout_ms, wait_stop_src.get_token());
    if (!res) return {res.error().message, true};

    const bool steered_early = ctx.steer_stop.stop_requested() && !ctx.stop.stop_requested();
    std::ostringstream ss;
    nlohmann::json agents_arr = nlohmann::json::array();
    bool any_running = false;
    bool all_running = !res.value().empty();
    for (const auto& a : res.value()) {
      if (a.running) any_running = true;
      else all_running = false;
      const std::string label = a.full_path.empty() ? a.agent_id : a.full_path;
      ss << "### " << label << " (" << a.role << ") — "
         << (a.running ? "still running" : (a.failed ? "failed" : "completed")) << "\n";
      if (a.failed) ss << "Error: " << a.last_error << "\n\n";
      else if (!a.running) ss << a.last_reply << "\n\n";
      if (ctx.for_program) {
        nlohmann::json row = {
            {"name", label},
            {"status", a.running ? "running" : (a.failed ? "failed" : "completed")},
        };
        if (a.failed) row["error"] = a.last_error;
        else if (!a.running) row["output"] = a.last_reply;
        agents_arr.push_back(std::move(row));
      }
    }
    const bool still_waiting = wait_any ? all_running : any_running;
    if (steered_early && still_waiting) {
      ss << "(paused wait early due to user steering message)\n";
    }
    agent::ToolResult tr{ss.str(), false};
    if (ctx.for_program) {
      tr.program_value = nlohmann::json{
          {"timedOut", steered_early ? false : still_waiting},
          {"agents", std::move(agents_arr)},
      };
    }
    return tr;
  }

private:
  std::shared_ptr<agent::AsyncAgentRegistry> reg_;
  std::shared_ptr<SubagentLiveState> state_;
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
        "Send a follow-up instruction or report to an existing subagent (or 'lead') within the current session tree.",
        {{"type", "object"},
         {"properties", {
             {"agent", {{"type", "string"}, {"description", "Target subagent name, agent_id, or 'lead'."}}},
             {"agent_id", {{"type", "string"}, {"description", "Alias for target subagent name or agent_id."}}},
             {"message", {{"type", "string"}}},
             {"run_in_background", {{"type", "boolean"}, {"description", "Continue asynchronously without blocking."}}},
         }},
         {"required", nlohmann::json::array({"message"})}},
    };
  }
  nlohmann::json outputSchema() const override {
    return {
        {"type", "object"},
        {"additionalProperties", false},
        {"properties", {
            {"delivered", {{"type", "boolean"}}},
            {"agent", {{"type", "string"}}},
            {"reply", {{"type", "string"}}},
        }},
        {"required", nlohmann::json::array({"delivered", "agent"})},
    };
  }
  bool spawnsNestedTurn() const noexcept override { return true; }
  int64_t defaultTimeoutMs() const noexcept override { return 600'000; }
  bool isEnabled(const agent::ToolActivationContext& act) const noexcept override {
    return act.delegation_depth <= std::max(0, state_ ? state_->maxDepth() : 1);
  }
  agent::ToolResult execute(const nlohmann::json& args, const agent::ToolExecutionContext& ctx) override {
    const std::string aid =
        args.value("agent", args.value("agent_id", args.value("recipient", std::string{})));
    const std::string msg = args.value("message", std::string{});
    if (aid.empty() || msg.empty()) return {"Both target 'agent' and 'message' must be non-empty", true};

    auto smgr = smgr_.lock();
    std::string root_id = smgr ? smgr->resolveRootSessionId(ctx.session_id) : std::string{};
    if (root_id.empty()) root_id = ctx.session_id;

    if (aid == "lead") {
      if (!smgr) return {"SessionManager unavailable", true};
      if (root_id == ctx.session_id) {
        return {"CANNOT_MESSAGE_SELF: Current session is already lead", true};
      }
      auto lead = smgr->findLiveSession(root_id);
      if (!lead) return {"LEAD_NOT_LIVE: Root lead session is not attached", true};
      const std::string sender = reg_ ? reg_->memberNameOf(root_id, ctx.session_id) : ctx.session_id;
      lead->enqueueMessage("[Message from `" + sender + "`]\n" + msg, agent::InboxTarget::Steering);
      if (reg_) reg_->markSentToParent(ctx.session_id);
      agent::ToolResult tr{"Delivered message to `lead`.", false};
      if (ctx.for_program) tr.program_value = nlohmann::json{{"delivered", true}, {"agent", "lead"}};
      return tr;
    }

    // 限定仅允许向同一根会话树内的子智能体发送消息
    if (smgr) {
      auto member = reg_->resolveMemberInTree(root_id, aid);
      if (!member) return {member.error().code + ": " + member.error().message, true};
      if (!member.value().first.empty() && member.value().first == ctx.session_id) {
        return {"CANNOT_MESSAGE_SELF: Cannot send_message to current session", true};
      }
    }

    const bool bg = args.value("run_in_background", false);
    auto parent = smgr ? smgr->findLiveSession(ctx.session_id) : nullptr;
    auto res = reg_->sendMessage(aid, msg, bg, parent, ctx.stop, state_ ? state_->maxActive() : 8);
    if (!res) return {res.error().message, true};
    const std::string label = res.value().full_path.empty() ? aid : res.value().full_path;
    if (bg || res.value().running) {
      agent::ToolResult tr{"Queued message for `" + label + "` (running in background).", false};
      if (ctx.for_program) tr.program_value = nlohmann::json{{"delivered", true}, {"agent", label}};
      return tr;
    }
    agent::ToolResult tr{"[" + label + "]\n" + res.value().last_reply, false};
    if (ctx.for_program) {
      tr.program_value = nlohmann::json{{"delivered", true}, {"agent", label}, {"reply", res.value().last_reply}};
    }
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
        "Cancel a currently running background subagent in the current session tree.",
        {{"type", "object"},
         {"properties", {{"agent", {{"type", "string"}}}, {"agent_id", {{"type", "string"}}}}},
         {"required", nlohmann::json::array()}},
    };
  }
  nlohmann::json outputSchema() const override {
    return {
        {"type", "object"},
        {"additionalProperties", false},
        {"properties", {
            {"interrupted", {{"type", "boolean"}}},
            {"agent", {{"type", "string"}}},
        }},
        {"required", nlohmann::json::array({"interrupted", "agent"})},
    };
  }
  bool isMutating() const noexcept override { return true; }
  bool isEnabled(const agent::ToolActivationContext& act) const noexcept override {
    const int max_d = state_ ? state_->maxDepth() : 1;
    return max_d > 0 && act.delegation_depth < max_d;
  }
  agent::ToolResult execute(const nlohmann::json& args, const agent::ToolExecutionContext& ctx) override {
    const std::string aid = args.value("agent", args.value("agent_id", std::string{}));
    if (aid.empty()) return {"Missing target 'agent' or 'agent_id'", true};
    if (aid == "lead") return {"CANNOT_INTERRUPT_LEAD: Root 'lead' agent cannot be interrupted via interrupt_agent", true};

    std::string target_slot_id = aid;
    if (auto smgr = smgr_.lock(); smgr && !ctx.session_id.empty()) {
      std::string root_id = smgr->resolveRootSessionId(ctx.session_id);
      if (root_id.empty()) root_id = ctx.session_id;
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

    auto res = reg_->interruptAgent(target_slot_id);
    if (!res) return {res.error().message, true};
    agent::ToolResult tr{"Interrupted subagent `" + aid + "`.", false};
    if (ctx.for_program) {
      tr.program_value = nlohmann::json{{"interrupted", true}, {"agent", aid}};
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
  ctx.registerTool(std::make_shared<WaitAgentTool>(out_async_reg, live_state));
  ctx.registerTool(std::make_shared<SendAgentMessageTool>(smgr, out_async_reg, live_state));
  ctx.registerTool(std::make_shared<InterruptAgentTool>(smgr, out_async_reg, live_state));

  ctx.registerTool(std::make_shared<TeamTaskCreateTool>(out_team_svc));
  ctx.registerTool(std::make_shared<TeamTaskListTool>(out_team_svc, out_async_reg));
  ctx.registerTool(std::make_shared<TeamTaskGetTool>(out_team_svc));
  ctx.registerTool(std::make_shared<TeamTaskUpdateTool>(out_team_svc));

  ctx.registerSlashCommand(
      {"goal", ctx.pluginId(), "创建长周期自主推进目标", "Start autonomous multi-round goal", "/goal <objective>"},
      [](const agent::SlashCommandInvocation& inv) -> Result<agent::SlashCommandOutcome> {
        if (inv.raw_args.empty()) {
          return Error::make(ErrorDomain::Tool, "MISSING_GOAL_OBJECTIVE", "用法: /goal <目标描述>");
        }
        std::string expanded =
            "Please establish an autonomous multi-round goal using `create_goal` with clear, verifiable acceptance "
            "criteria for the following objective, then systematically execute and verify each criterion until all "
            "are met:\n\n" +
            inv.raw_args;
        return agent::SlashCommandOutcome{agent::SlashCommandOutcome::Kind::SubmitPrompt, std::move(expanded)};
      });
}

}  // namespace dsh::plugin
