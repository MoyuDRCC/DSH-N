#include "plugin/builtins/builtin_registrars.h"

#include "plugin/builtins/subagent_mount.h"

#include <algorithm>
#include <memory>
#include <mutex>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

namespace dsh::plugin {

void updateMountedSubagentConfig(const SubagentMountConfig& cfg);

SubagentModelRouteAuthorization collectAuthorizedSubagentRoutes(const SubagentMountConfig& cfg,
                                                                 std::string_view parent_provider,
                                                                 std::string_view parent_model) {
  SubagentModelRouteAuthorization out;
  if (!cfg.allow_model_selection) return out;
  auto add = [&out](std::string route) {
    if (route.empty()) return;
    if (std::find(out.routes.begin(), out.routes.end(), route) == out.routes.end()) {
      out.routes.push_back(std::move(route));
    }
  };
  // 手动授权列表始终生效，重复项按首次出现去重
  for (const auto& route : cfg.allowed_models) add(route);
  if (!cfg.allow_parent_model.has_value()) {
    // 旧配置只认显式列表，空白名单 fail-closed
    if (out.routes.empty()) {
      out.error =
          "INVALID_MODEL_SELECTION_SETTINGS: Enabled subagent model selection requires at least one allowed model.";
    }
    return out;
  }
  // 新语义：显式设置后默认模型始终获授权；allow_parent_model 为 true 或未设置默认模型时追加父路由
  add(cfg.default_model);
  if (!parent_provider.empty() && !parent_model.empty() &&
      (*cfg.allow_parent_model || cfg.default_model.empty())) {
    add(std::string(parent_provider) + "/" + std::string(parent_model));
  }
  if (out.routes.empty()) {
    out.error = "INVALID_MODEL_SELECTION_SETTINGS: Enabled subagent model selection has no authorized model route.";
  }
  return out;
}

bool isSubagentRouteAuthorized(const SubagentModelRouteAuthorization& auth,
                               std::string_view provider, std::string_view model) {
  if (provider.empty() || model.empty()) return false;
  const std::string combined = std::string(provider) + "/" + std::string(model);
  return std::find(auth.routes.begin(), auth.routes.end(), combined) != auth.routes.end();
}

namespace {

SubagentMountConfig parseSubagentConfig(const nlohmann::json& raw) {
  SubagentMountConfig cfg;
  const int64_t raw_depth =
      (raw.is_object() && raw.contains("max_depth") && raw["max_depth"].is_number_integer())
          ? raw["max_depth"].get<int64_t>()
          : 1;
  const int64_t raw_active =
      (raw.is_object() && raw.contains("max_active") && raw["max_active"].is_number_integer())
          ? raw["max_active"].get<int64_t>()
          : 8;
  cfg.max_depth = static_cast<int>(std::max<int64_t>(0, raw_depth));
  cfg.max_active = static_cast<size_t>(std::max<int64_t>(1, raw_active));
  if (raw.is_object() && raw.contains("default_model")) {
    if (raw["default_model"].is_string()) {
      cfg.default_model = raw["default_model"].get<std::string>();
    } else if (raw["default_model"].is_object()) {
      const std::string p = raw["default_model"].value("provider", std::string{});
      const std::string m = raw["default_model"].value("model", std::string{});
      if (!p.empty() && !m.empty()) cfg.default_model = p + "/" + m;
    }
  }
  cfg.allow_model_selection = raw.value("allow_model_selection", false);
  if (raw.contains("allowed_models") && raw["allowed_models"].is_array()) {
    for (const auto& item : raw["allowed_models"]) {
      if (item.is_string() && !item.get<std::string>().empty()) {
        cfg.allowed_models.push_back(item.get<std::string>());
      } else if (item.is_object()) {
        const std::string p = item.value("provider", std::string{});
        const std::string m = item.value("model", std::string{});
        if (!p.empty() && !m.empty()) cfg.allowed_models.push_back(p + "/" + m);
      }
    }
  }
  // 仅显式布尔值生效；缺键或 null 均保持旧语义
  if (raw.is_object() && raw.contains("allow_parent_model") && raw["allow_parent_model"].is_boolean()) {
    cfg.allow_parent_model = raw["allow_parent_model"].get<bool>();
  }
  if (raw.is_object() && raw.contains("allowed_agent_presets") && raw["allowed_agent_presets"].is_array()) {
    for (const auto& item : raw["allowed_agent_presets"]) {
      if (!item.is_string() || item.get<std::string>().empty()) continue;
      const std::string id = item.get<std::string>();
      if (std::find(cfg.allowed_agent_presets.begin(), cfg.allowed_agent_presets.end(), id) ==
          cfg.allowed_agent_presets.end()) {
        cfg.allowed_agent_presets.push_back(id);
      }
    }
  }
  if (raw.is_object() && raw.contains("default_agent_preset") && raw["default_agent_preset"].is_string()) {
    cfg.default_agent_preset = raw["default_agent_preset"].get<std::string>();
  }
  cfg.allow_fork = raw.value("allow_fork", true);
  cfg.team_max_tasks = static_cast<size_t>(std::clamp(raw.value("team_max_tasks", 256), 1, 4096));
  cfg.team_default_enabled = raw.value("team_default_enabled", false);
  return cfg;
}

class SharedSubagentConfig {
public:
  explicit SharedSubagentConfig(SubagentMountConfig cfg) : cfg_(std::move(cfg)) {}

  void set(SubagentMountConfig cfg) {
    std::scoped_lock lk(mu_);
    cfg_ = std::move(cfg);
  }

  SubagentMountConfig get() const {
    std::scoped_lock lk(mu_);
    return cfg_;
  }

private:
  mutable std::mutex mu_;
  SubagentMountConfig cfg_;
};

// 查询当前会话允许委派子智能体使用的提供商、模型与推理等级目录
class ListSubagentModelsTool final : public agent::ITool {
public:
  ListSubagentModelsTool(std::shared_ptr<llm::ProviderRegistry> providers,
                         std::shared_ptr<agent::SessionManager> smgr,
                         std::shared_ptr<SharedSubagentConfig> cfg)
      : providers_(std::move(providers)), smgr_(std::move(smgr)), cfg_(std::move(cfg)) {}

  llm::ToolSchema schema() const override {
    return {
        "list_subagent_models",
        "Inspect LLM providers, models, and reasoning effort levels authorized for subagent delegation.",
        {{"type", "object"},
         {"properties", {
             {"provider", {{"type", "string"}, {"description", "Optional provider ID to list authorized models."}}},
             {"model", {{"type", "string"}, {"description", "Optional model ID (with 'provider') to inspect reasoning efforts."}}},
         }},
         {"required", nlohmann::json::array()}},
    };
  }

  bool isConcurrencySafe(const nlohmann::json&) const noexcept override { return true; }

  agent::ToolPresentation presentCall(const nlohmann::json& args, std::string_view) const override {
    std::string sub = args.value("provider", std::string{});
    const std::string m = args.value("model", std::string{});
    if (!m.empty()) sub = sub.empty() ? m : (sub + "/" + m);
    return {"read", "查询可用子智能体模型", std::move(sub), {}};
  }

  agent::ToolResult execute(const nlohmann::json& args, const agent::ToolExecutionContext& ctx) override {
    auto providers = providers_.lock();
    if (!providers) return {"(no LLM providers)", false};

    const SubagentMountConfig cfg = cfg_ ? cfg_->get() : SubagentMountConfig{};

    std::string parent_prov;
    std::string parent_mod;
    if (auto smgr = smgr_.lock()) {
      if (auto loop = smgr->findLiveSession(ctx.session_id)) {
        parent_prov = loop->options().selection.provider;
        parent_mod = loop->options().selection.model;
      }
    }

    // 与 spawn 共用同一授权规则；配置无效或没有任何授权路由时 fail-closed
    SubagentModelRouteAuthorization auth;
    if (cfg.allow_model_selection) {
      auth = collectAuthorizedSubagentRoutes(cfg, parent_prov, parent_mod);
      if (!auth.error.empty()) return {auth.error, true};
    }

    auto isRouteAllowed = [&](std::string_view prov_id, std::string_view mod_id) -> bool {
      if (cfg.allow_model_selection) {
        return isSubagentRouteAuthorized(auth, prov_id, mod_id);
      }
      // 未开启白名单时仅允许当前父会话路由
      return !parent_prov.empty() && !parent_mod.empty() &&
             prov_id == parent_prov && mod_id == parent_mod;
    };

    std::string req_prov = (args.contains("provider") && args["provider"].is_string())
                               ? args["provider"].get<std::string>()
                               : std::string{};
    std::string req_mod = (args.contains("model") && args["model"].is_string())
                              ? args["model"].get<std::string>()
                              : std::string{};
    if (req_prov.empty() && !req_mod.empty()) {
      const size_t slash = req_mod.find('/');
      if (slash != std::string::npos && slash > 0 && slash + 1 < req_mod.size()) {
        req_prov = req_mod.substr(0, slash);
        req_mod = req_mod.substr(slash + 1);
      } else {
        return {"INVALID_ARGUMENTS: 'provider' is required when 'model' is specified", true};
      }
    }

    const auto all_providers = providers->listProviders();
    if (all_providers.empty()) return {"(no LLM providers)", false};

    // 1) 无参数：列出存在可用授权模型的提供商
    if (req_prov.empty()) {
      std::ostringstream ss;
      size_t count = 0;
      for (const auto& p : all_providers) {
        bool any_allowed = false;
        if (cfg.allow_model_selection) {
          const std::string prefix = p.id + "/";
          for (const auto& entry : auth.routes) {
            if (entry.starts_with(prefix) && entry.size() > prefix.size()) {
              any_allowed = true;
              break;
            }
          }
        } else {
          any_allowed = (!parent_prov.empty() && !parent_mod.empty() && p.id == parent_prov);
        }
        if (!any_allowed) continue;
        ss << p.id << " — " << (p.display_name.empty() ? p.id : p.display_name) << "\n";
        ++count;
      }
      if (count == 0) return {"(no authorized subagent providers)", false};
      return {ss.str(), false};
    }

    auto prov_ptr = providers->find(req_prov);
    if (!prov_ptr) {
      return {"LLM_PROVIDER_NOT_FOUND: Unknown provider '" + req_prov + "'", true};
    }
    const auto pinfo = prov_ptr->info();

    // 2) 仅指定 provider：列出该提供商下授权的模型列表
    if (req_mod.empty()) {
      std::ostringstream ss;
      size_t count = 0;
      for (const auto& m : pinfo.models) {
        if (!isRouteAllowed(req_prov, m.id)) continue;
        ss << req_prov << "/" << m.id << " — " << (m.name.empty() ? m.id : m.name) << "\n";
        ++count;
      }
      if (count == 0) {
        return {"MODEL_ROUTE_NOT_ALLOWED: No authorized subagent models under provider '" + req_prov + "'", true};
      }
      return {ss.str(), false};
    }

    // 3) 指定 provider + model：返回模型详情与支持的推理等级
    if (!isRouteAllowed(req_prov, req_mod)) {
      return {"MODEL_ROUTE_NOT_ALLOWED: Model '" + req_prov + "/" + req_mod +
                  "' is not authorized for subagent delegation",
              true};
    }
    auto mdef = providers->findModelDefinition(req_prov, req_mod);
    if (!mdef.has_value()) {
      return {"LLM_MODEL_NOT_FOUND: Unknown model '" + req_prov + "/" + req_mod + "'", true};
    }

    std::ostringstream ss;
    ss << req_prov << "/" << mdef->id << " — " << (mdef->name.empty() ? mdef->id : mdef->name) << "\n";
    const int64_t cw = mdef->context_window > 0 ? mdef->context_window : pinfo.default_context_window;
    if (cw > 0) ss << "Context window: " << cw << "\n";
    if (mdef->max_tokens > 0) ss << "Max output tokens: " << mdef->max_tokens << "\n";
    ss << "Reasoning efforts:\n";
    if (mdef->has_reasoning_efforts && !mdef->reasoning_efforts.empty()) {
      for (const auto& [level, _] : mdef->reasoning_efforts) {
        ss << "- " << level << "\n";
      }
    } else {
      ss << "(no advertised reasoning efforts)\n";
    }
    return {ss.str(), false};
  }

private:
  std::weak_ptr<llm::ProviderRegistry> providers_;
  std::weak_ptr<agent::SessionManager> smgr_;
  std::shared_ptr<SharedSubagentConfig> cfg_;
};

// 子智能体与团队协作插件 (spawn/fork + 异步控制 + 共享任务板)
class SubagentBuiltinPlugin final : public IPlugin {
public:
  Result<void> activate(PluginContext& ctx) override {
    const SubagentMountConfig cfg = parseSubagentConfig(ctx.config());
    activated_cfg_ = cfg;
    cfg_holder_ = std::make_shared<SharedSubagentConfig>(cfg);

    mountMultiAgentAndGoalTools(ctx, async_reg_, team_svc_, cfg);
    ctx.registerTool(std::make_shared<ListSubagentModelsTool>(
        ctx.providersPtr(), ctx.sessionManagerPtr(), cfg_holder_));

    ctx.defer([areg = async_reg_]() {
      if (areg) areg->shutdownAll();
    });
    return Result<void>::success();
  }

  bool onConfigChanged(const nlohmann::json& new_cfg) override {
    const SubagentMountConfig parsed = parseSubagentConfig(new_cfg);
    // 若影响工具注册集合或 TeamService 构造不变量的字段变更，触发完整热重载
    if (parsed.allow_fork != activated_cfg_.allow_fork ||
        parsed.team_default_enabled != activated_cfg_.team_default_enabled ||
        parsed.team_max_tasks != activated_cfg_.team_max_tasks) {
      return false;
    }
    if (cfg_holder_) cfg_holder_->set(parsed);
    if (async_reg_) async_reg_->setMaxActive(parsed.max_active);
    updateMountedSubagentConfig(parsed);
    return true;
  }

private:
  SubagentMountConfig activated_cfg_;
  std::shared_ptr<SharedSubagentConfig> cfg_holder_;
  std::shared_ptr<agent::AsyncAgentRegistry> async_reg_;
  std::shared_ptr<agent::TeamService> team_svc_;
};

}  // namespace

void registerSubagentBuiltinPlugin(PluginManager& mgr, const compat::NativeUiConfig& initial_cfg) {
  (void)initial_cfg;
  PluginManifest m;
  m.id = "subagent";
  m.package_name = "@deepseek-ai/dsh-subagent";
  m.name_zh = "子智能体";
  m.name_en = "Subagent";
  m.desc_zh = "设置子智能体的递归层级、数量和模型。";
  m.desc_en = "Set Subagent recursion depth, count, and models.";
  m.icon = "bot";
  m.default_enabled = true;
  m.listed_by_default = true;
  m.config_schema = {
      {"max_depth", "最大递归深度", "Max recursion depth",
       "0 表示禁用子智能体，1 表示只允许主智能体创建子智能体，以此类推。",
       "0 disables subagents, 1 allows only the main agent to spawn subagents, and so on.",
       ConfigFieldKind::Int, 1, 0, 0, {}},
      {"max_active", "子智能体并行数量上限", "Max parallel subagents",
       "同一会话下最多同时存活的子智能体总数；达到上限时会拒绝创建新的子智能体。",
       "Maximum total live subagents under the same root session; new spawns are rejected when reached.",
       ConfigFieldKind::Int, 8, 1, 0, {}},
      {"default_model", "子智能体默认模型", "Default Subagent model",
       "父智能体未指定模型时使用此项；留空表示与父 Agent 相同。",
       "Used when an agent starts a Subagent without choosing a model; leave blank to inherit the parent agent.",
       ConfigFieldKind::String, std::string{}, 0, 0, {}},
      {"allow_model_selection", "允许 Agent 为子智能体选择模型", "Allow Agent to choose subagent model",
       "开启后，Agent 可从允许的模型列表中为子智能体指定模型。",
       "When enabled, the Agent may pick a model for each subagent from the allowed list.",
       ConfigFieldKind::Bool, false, 0, 0, {}},
      {"allowed_models", "允许使用的模型列表", "Allowed models",
       "格式为 provider/model；开启「允许 Agent 为子智能体选择模型」时至少需配置一个模型。",
       "Entries in provider/model format; at least one model is required when model selection is enabled.",
       ConfigFieldKind::StringList, nlohmann::json::array(), 0, 0, {}},
      {"allow_parent_model", "允许使用父 Agent 当前模型", "Allow the parent Agent's model",
       "可选。留空保留旧配置语义（仅授权模型列表）；设置后默认模型始终获授权，设为 true 时父 Agent 当前模型也获授权，设为 false 且未设置默认模型时仍继承父模型。",
       "Optional. Leave blank for legacy behavior (only the allowed models list). When set, the default model is always authorized; true also authorizes the parent Agent's current model, and false still falls back to the parent model when no default is set.",
       // 默认值留 null：resolveEffectiveConfig 不物化缺省键，parseSubagentConfig 才能区分旧配置
       ConfigFieldKind::Bool, nlohmann::json(), 0, 0, {}},
      {"allowed_agent_presets", "允许的 Agent 预设列表", "Allowed agent presets",
       "仅当列表非空时，subagent 才向模型暴露 agent_preset 字段并把选择限制在这些预设 ID 内；留空则不暴露并保持继承父预设的默认行为。",
       "Only a non-empty list exposes agent_preset to the model and restricts selection to these preset IDs; leave empty to keep the field hidden and inherit the parent preset.",
       ConfigFieldKind::StringList, nlohmann::json::array(), 0, 0, {}},
      {"default_agent_preset", "默认子智能体预设", "Default subagent preset",
       "仅本地 spawn 生效：显式 agent_preset 缺失时使用该预设；留空则继承父预设。fork 不接受预设覆盖。若配置了允许列表，该默认值必须包含在列表中。",
       "Local spawn only: used when agent_preset is omitted; leave empty to inherit the parent preset. Fork does not accept preset overrides. When an allowlist is configured, the default must be included in it.",
       ConfigFieldKind::String, std::string{}, 0, 0, {}},
  };
  m.declared_components = {
      {"tool", "subagent", "Spawn an isolated child agent session", true, true,
       "创建独立上下文的子智能体会话"},
      {"tool", "subagent_fork", "Fork a child agent inheriting the current conversation prefix", true, true,
       "分叉继承当前对话前缀的子智能体"},
      {"tool", "list_subagent_models", "Inspect providers, models, and reasoning efforts authorized for subagents", true, true,
       "查询允许委派子智能体使用的模型与推理等级"},
      {"tool", "list_agents", "List the collaboration tree and active subagent capacity", true, true,
       "列出当前会话协作树与子智能体并发配额"},
      {"tool", "wait_agent", "Wait for background subagents to complete", true, true,
       "等待后台子智能体完成并获取结果"},
      {"tool", "send_message", "Send a follow-up message to an existing subagent or lead", true, true,
       "向已有子智能体或主智能体发送后续消息"},
      {"tool", "interrupt_agent", "Cancel a running background subagent", true, true,
       "中断正在运行的后台子智能体"},
      {"tool", "team_task_create", "Create a pending task on the shared Team task board", true, true,
       "在共享团队任务板上创建待办任务"},
      {"tool", "team_task_list", "List shared tasks on the Team task board", true, true,
       "列出共享团队任务板上的任务"},
      {"tool", "team_task_get", "Read full details of one shared Team task", true, true,
       "读取单个共享团队任务的完整详情"},
      {"tool", "team_task_update", "Compare-and-set update a shared Team task", true, true,
       "原子更新或认领共享团队任务"},
      {"command", "/goal", "Start autonomous multi-round goal", true, true,
       "创建长周期自主推进目标"},
      {"service", "team-service", "Shared Team task board coordination service", true, false,
       "共享团队任务板协调服务"},
  };
  mgr.registerBuiltin(std::move(m), []() { return std::make_unique<SubagentBuiltinPlugin>(); });
}

}  // namespace dsh::plugin
