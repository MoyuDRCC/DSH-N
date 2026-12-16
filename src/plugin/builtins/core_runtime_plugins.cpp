#include "plugin/builtins/builtin_registrars.h"

#include "agent/agents_instructions_tracker.h"
#include "agent/tool_batch.h"
#include "base/utf.h"
#include "exec/tools/builtin_tools.h"
#include "proto/lsp_client.h"

#include <algorithm>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace dsh::plugin {

namespace {

// ---- 1. 上下文与技能目录发现插件 (runtime-context) ----
class RuntimeContextBuiltinPlugin final : public IPlugin {
public:
  Result<void> activate(PluginContext& ctx) override {
    const bool load_agents_md = ctx.config().value("load_agents_md", true);
    const bool load_skills = ctx.config().value("load_skills", true);
    const std::string extra_rules = ctx.config().value("global_instructions", std::string{});

    ctx.intercept<agent::SessionBootstrapContext>(
        [load_agents_md, load_skills, extra_rules](agent::SessionBootstrapContext& boot,
                                                   const std::function<void()>& next) {
          boot.enable_default_agents_md = load_agents_md;
          boot.enable_default_skills = load_skills;
          if (!extra_rules.empty()) {
            boot.extra_items.push_back({
                "runtime-context",
                "global-instructions",
                extra_rules,
                {},
                agent::SessionBootstrapItem::Target::RuntimeContext,
                130,
                false,
            });
          }
          next();
        });

    // 动态发现子目录嵌套 AGENTS.md / CLAUDE.md（基于 mtime + sha256 去重与热重载）
    if (load_agents_md) {
      auto trackers = std::make_shared<std::unordered_map<std::string, std::shared_ptr<agent::AgentsInstructionsTracker>>>();
      auto trackers_mu = std::make_shared<std::mutex>();
      ctx.on<agent::SessionDisposedNotice>(
          [trackers, trackers_mu](const agent::SessionDisposedNotice& ev) {
            std::scoped_lock lk(*trackers_mu);
            trackers->erase(ev.session_id);
          });
      ctx.intercept<agent::ToolPreExecuteContext>(
          [trackers, trackers_mu](agent::ToolPreExecuteContext& pre, const std::function<void()>& next) {
            if (!pre.workspace_root.empty() && !pre.workspace_root.starts_with("ssh://") && pre.parsed_args.is_object()) {
              std::string path_arg;
              for (const char* k : {"file_path", "path"}) {
                if (pre.parsed_args.contains(k) && pre.parsed_args[k].is_string()) {
                  path_arg = pre.parsed_args[k].get<std::string>();
                  break;
                }
              }
              if (!path_arg.empty()) {
                std::shared_ptr<agent::AgentsInstructionsTracker> tr;
                {
                  std::scoped_lock lk(*trackers_mu);
                  auto& slot = (*trackers)[pre.session_id];
                  if (!slot) {
                    slot = std::make_shared<agent::AgentsInstructionsTracker>(
                        std::filesystem::path(utf::utf8ToWide(pre.workspace_root)));
                  }
                  tr = slot;
                }
                for (const auto& msg : tr->observeTouchedPath(path_arg)) {
                  for (const auto& blk : msg.content) {
                    if (!blk.text.empty()) {
                      if (!pre.injected_reminder.empty()) pre.injected_reminder.push_back('\n');
                      pre.injected_reminder.append(blk.text);
                    }
                  }
                }
              }
            }
            next();
          });
    }
    return Result<void>::success();
  }
};

// ---- 2. Agent 循环与终端执行运行限制插件 ----
class AgentLoopBuiltinPlugin final : public IPlugin {
public:
  Result<void> activate(PluginContext& ctx) override {
    applyConfig(ctx.config());
    ctx.defer([]() { agent::setDefaultMaxParallelToolCalls(10); });
    return Result<void>::success();
  }

  bool onConfigChanged(const nlohmann::json& new_cfg) override {
    applyConfig(new_cfg);
    return true;
  }

private:
  static void applyConfig(const nlohmann::json& cfg) {
    const int64_t raw = (cfg.is_object() && cfg.contains("max_parallel") && cfg["max_parallel"].is_number_integer())
                            ? cfg["max_parallel"].get<int64_t>()
                            : 10;
    agent::setDefaultMaxParallelToolCalls(static_cast<size_t>(std::max<int64_t>(1, raw)));
  }
};

class ShellBuiltinPlugin final : public IPlugin {
public:
  Result<void> activate(PluginContext& ctx) override {
    applyConfig(ctx.config());

    // 非 auto 访问模式下，仅当命令显式请求的 sandbox_permissions 严格宽于当前会话生效沙箱时才升级人工审批
    std::weak_ptr<agent::SessionManager> weak_smgr = ctx.sessionManagerPtr();
    ctx.intercept<agent::ToolPreExecuteContext>(
        [weak_smgr](agent::ToolPreExecuteContext& pre, const std::function<void()>& next) {
          if ((pre.tool_name == "bash" || pre.tool_name == "pwsh" ||
               pre.tool_name == "run_shell" || pre.tool_name == "shell") &&
              pre.parsed_args.is_object()) {
            bool is_auto_policy = false;
            agent::SandboxMode effective_sandbox = agent::SandboxMode::WorkspaceWrite;
            if (auto smgr = weak_smgr.lock()) {
              if (auto live = smgr->findLiveSession(pre.session_id)) {
                is_auto_policy = (live->permissionPreset() == "auto" || live->approvalPolicy() == "auto");
                effective_sandbox = live->sandboxMode();
              } else {
                const auto def = smgr->defaultAgentOptions();
                is_auto_policy = (def.permission_preset == "auto" || def.approval_policy == "auto");
                effective_sandbox = def.sandbox_mode;
              }
            }
            if (!is_auto_policy) {
              const std::string sp = pre.parsed_args.value("sandbox_permissions", std::string{});
              if (agent::isStrictlyWiderSandboxRequest(sp, effective_sandbox)) {
                const std::string just = pre.parsed_args.value(
                    "justification", std::string{"Shell command requested wider sandbox permissions"});
                pre.propose(agent::ApprovalDecision::AskUser, just);
              }
            }
          }
          next();
        });

    ctx.defer([]() { exec::setShellRuntimeLimits({120'000, 64'000}); });
    return Result<void>::success();
  }

  bool onConfigChanged(const nlohmann::json& new_cfg) override {
    applyConfig(new_cfg);
    return true;
  }

private:
  static void applyConfig(const nlohmann::json& cfg) {
    exec::ShellRuntimeLimits limits;
    const int64_t raw_timeout =
        (cfg.is_object() && cfg.contains("timeout_ms") && cfg["timeout_ms"].is_number_integer())
            ? cfg["timeout_ms"].get<int64_t>()
            : 120'000;
    const int64_t raw_max_bytes =
        (cfg.is_object() && cfg.contains("max_output_bytes") && cfg["max_output_bytes"].is_number_integer())
            ? cfg["max_output_bytes"].get<int64_t>()
            : 64'000;
    limits.default_timeout_ms = std::max<int64_t>(1, raw_timeout);
    limits.max_output_bytes = static_cast<size_t>(std::max<int64_t>(1, raw_max_bytes));
    exec::setShellRuntimeLimits(limits);
  }
};

class LspBuiltinPlugin final : public IPlugin {
public:
  explicit LspBuiltinPlugin(std::vector<compat::LspServerConfig> custom_servers)
      : custom_servers_(std::move(custom_servers)) {}

  Result<void> activate(PluginContext& ctx) override {
    auto mgr = std::make_shared<proto::StdioLspSessionManager>();
    for (const auto& s : custom_servers_) {
      if (!s.language_id.empty() && !s.command.empty()) {
        mgr->setServerOverride(s.language_id, proto::LspServerSpec{s.language_id, s.command, s.args});
      }
    }
    agent::ToolRegistry temp_reg;
    proto::registerLspTool(temp_reg, mgr);
    if (auto lsp_tool = temp_reg.find("lsp")) {
      ctx.registerTool(std::move(lsp_tool));
    }
    ctx.defer([mgr]() { mgr->shutdownAll(); });
    return Result<void>::success();
  }

private:
  std::vector<compat::LspServerConfig> custom_servers_;
};

}  // namespace

void registerCoreRuntimeBuiltinPlugins(PluginManager& mgr, const compat::NativeUiConfig& initial_cfg) {
  {
    PluginManifest m;
    m.id = "agent-loop";
    m.package_name = "@deepseek-ai/dsh-agent-loop";
    m.name_zh = "Agent 循环";
    m.name_en = "Agent loop";
    m.desc_zh = "控制 Agent 派发工具调用的方式。";
    m.desc_en = "Control how the Agent dispatches tool calls.";
    m.icon = "sparkle";
    m.default_enabled = true;
    m.listed_by_default = true;
    m.config_schema = {
        {"max_parallel", "并行工具调用数", "Parallel tool calls",
         "同一步内最多同时运行多少个可并行的调用。",
         "Upper bound on parallel-safe calls running at once within one step.",
         ConfigFieldKind::Int, 10, 1, 0, {}},
    };
    m.declared_components = {
        {"service", "agent-loop", "Parallel tool dispatch concurrency controller", true, false,
         "并行工具派发并发度控制服务"},
    };
    mgr.registerBuiltin(std::move(m), []() { return std::make_unique<AgentLoopBuiltinPlugin>(); });
  }

  {
    PluginManifest m;
    m.id = "shell";
    m.package_name = "@deepseek-ai/dsh-tool-shell";
    m.name_zh = "终端";
    m.name_en = "Shell";
    m.desc_zh = "限制每条命令最多能跑多久、最多输出多少内容。";
    m.desc_en = "Limit how long each command may run and how much it may output.";
    m.icon = "terminal";
    m.default_enabled = true;
    m.listed_by_default = true;
    m.config_schema = {
        {"timeout_ms", "命令超时（毫秒）", "Command timeout (ms)",
         "单条命令允许运行多久，超时即终止。",
         "How long one command may run before it is terminated.",
         ConfigFieldKind::Int, 120000, 1, 0, {}},
        {"max_output_bytes", "单流输出上限（字节）", "Output cap per stream (bytes)",
         "超出部分会转存到临时文件，而不是被丢弃。",
         "Output beyond this spills to a temporary file rather than being lost.",
         ConfigFieldKind::Int, 64000, 1, 0, {}},
    };
    m.declared_components = {
        {"service", "shell-runtime", "Shell command timeout, output spill cap, and escalation gate", true, false,
         "终端命令超时、输出转存上限与提权审批服务"},
    };
    mgr.registerBuiltin(std::move(m), []() { return std::make_unique<ShellBuiltinPlugin>(); });
  }

  {
    PluginManifest m;
    m.id = "runtime-context";
    m.name_zh = "工作区指令与技能发现";
    m.name_en = "Workspace Rules & Skills";
    m.desc_zh = "新会话首轮自动发现并注入多层级 AGENTS.md 规范与 SKILL.md 技能目录";
    m.desc_en = "Automatically discover and inject AGENTS.md instructions and SKILL.md catalogs";
    m.icon = "sparkle";
    m.default_enabled = true;
    m.listed_by_default = false;
    m.hidden_from_manager = true;
    m.config_schema = {
        {"load_agents_md", "自动加载工作区 AGENTS.md", "Auto-load AGENTS.md", "扫描工作区目录注入项目研发规范",
         "Inject AGENTS.md instructions on session start", ConfigFieldKind::Bool, true, 0, 0, {}},
        {"load_skills", "自动挂载本地 Skills 目录", "Auto-discover Skills", "扫描 ~/.dsh/skills 与 .agents/skills",
         "Discover SKILL.md directories", ConfigFieldKind::Bool, true, 0, 0, {}},
        {"global_instructions", "附加全局补充规范", "Global Instructions", "向所有新会话统一追加的自定义系统提醒",
         "Additional instructions injected into every new session", ConfigFieldKind::String, "", 0, 0, {}},
    };
    m.declared_components = {
        {"service", "runtime-context", "AGENTS.md and SKILL.md bootstrap discovery", true, false,
         "工作区 AGENTS.md 与 SKILL.md 启动发现服务"},
    };
    mgr.registerBuiltin(std::move(m), []() { return std::make_unique<RuntimeContextBuiltinPlugin>(); });
  }

  {
    PluginManifest m;
    m.id = "lsp-bridge";
    m.package_name = "@deepseek-ai/dsh-tool-lsp";
    m.name_zh = "LSP 语言服务";
    m.name_en = "LSP Language Server";
    m.desc_zh = "按语言按需启动本地 Stdio LSP（支持自定义 lspServers 覆盖），提供符号定义、引用、实现与悬停查询";
    m.desc_en = "On-demand Stdio LSP code navigation with custom lspServers configuration support";
    m.icon = "compass";
    m.default_enabled = true;
    m.listed_by_default = false;
    m.hidden_from_manager = true;
    auto lsp_servers = initial_cfg.lsp_servers;
    mgr.registerBuiltin(std::move(m), [lsp_servers = std::move(lsp_servers)]() {
      return std::make_unique<LspBuiltinPlugin>(lsp_servers);
    });
  }
}

}  // namespace dsh::plugin
