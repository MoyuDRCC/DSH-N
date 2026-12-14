#include "plugin/builtins/connectors_service.h"
#include "plugin/plugin_manager.h"
#include "plugin/services/cli_account_service.h"
#include "plugin/services/connector_account_service.h"
#include "plugin/services/mcp_manager_service.h"
#include "plugin/services/upstream_skills_service.h"

#include "agent/agent_hooks.h"
#include "base/log.h"

#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace dsh::plugin {

namespace {

// 从 initial_cfg.plugins["upstream-skills"].config 提取可选镜像前缀与单源超时覆盖
void extractUpstreamSkillsDefaults(const compat::NativeUiConfig& initial_cfg,
                                   std::vector<std::string>& out_urls,
                                   int64_t& out_timeout_ms) {
  out_urls = {"https://codeload.github.com"};
  out_timeout_ms = UpstreamSkillsService::kDefaultTimeoutMs;

  auto it = initial_cfg.plugins.find("upstream-skills");
  if (it == initial_cfg.plugins.end() || !it->second.config.is_object()) return;
  const auto& cfg = it->second.config;

  if (cfg.contains("skillsUrls") && cfg["skillsUrls"].is_array()) {
    std::vector<std::string> parsed;
    for (const auto& item : cfg["skillsUrls"]) {
      if (item.is_string() && UpstreamSkillsService::isValidSkillsBaseUrl(item.get<std::string>())) {
        parsed.push_back(item.get<std::string>());
      }
    }
    if (!parsed.empty()) out_urls = std::move(parsed);
  }
  if (cfg.contains("skillsTimeoutMs") && cfg["skillsTimeoutMs"].is_number_integer()) {
    const int64_t ms = cfg["skillsTimeoutMs"].get<int64_t>();
    if (ms > 0) out_timeout_ms = ms;
  }
}

// 隐藏常驻连接器核心底座插件：
// - 装配并提供 ConnectorAccountService / CliAccountService / UpstreamSkillsService /
//   McpManagerService / ConnectorsService 五大无 UI 运行时服务；
// - 通过 SessionBootstrapContext 拦截器按宿主环境注入 CLI 路径上下文（PLUGIN_CLIS:220）
//   与已连接 MCP 服务器指令段落（MCP_SERVERS:3100）；
// - 经 PluginContext::registerShutdownHook 挂载并发 3s 停机收敛钩子，保证安全有序退出。
class ConnectorRuntimeBuiltinPlugin final : public IPlugin {
public:
  ConnectorRuntimeBuiltinPlugin(std::vector<compat::McpServerConfig> initial_servers,
                                std::vector<std::string> upstream_urls,
                                int64_t upstream_timeout_ms)
      : initial_servers_(std::move(initial_servers)),
        upstream_urls_(std::move(upstream_urls)),
        upstream_timeout_ms_(upstream_timeout_ms) {}

  Result<void> activate(PluginContext& ctx) override {
    auto account_svc = std::make_shared<ConnectorAccountService>(ctx.openExternalUrlFn());
    auto cli_svc = std::make_shared<CliAccountService>(
        account_svc, ctx.connectorIoPool(), ctx.connectorIoStop());
    auto upstream_svc = std::make_shared<UpstreamSkillsService>(
        ctx.dshHome(), ctx.httpPtr(), ctx.dynamicSkills(), ctx.connectorIoPool(),
        ctx.connectorIoStop(), upstream_urls_, upstream_timeout_ms_);
    auto mcp_svc = std::make_shared<McpManagerService>(
        ctx.toolsPtr(), ctx.httpPtr(), ctx.credentialStorePtr(), account_svc,
        ctx.connectorIoPool(), ctx.connectorIoStop());
    auto connectors_svc = std::make_shared<ConnectorsService>(
        ctx.configStore(), ctx.credentialStorePtr(), mcp_svc, initial_servers_);

    ctx.provideService<ConnectorAccountService>(account_svc);
    ctx.provideService<CliAccountService>(cli_svc);
    ctx.provideService<UpstreamSkillsService>(upstream_svc);
    ctx.provideService<McpManagerService>(mcp_svc);
    ctx.provideService<ConnectorsService>(connectors_svc);

    // 注册 3s 有界停机收敛钩子（在 PluginManager::shutdownAll 步骤 3 并发执行，按具名键防重启重复累积）
    ctx.registerShutdownHook([cli_svc]() { cli_svc->shutdown(3'000); }, "cli-account");
    ctx.registerShutdownHook([upstream_svc]() { upstream_svc->shutdown(3'000); }, "upstream-skills");
    ctx.registerShutdownHook([mcp_svc]() { mcp_svc->shutdown(3'000); }, "mcp-manager");

    // 首轮与每步上下文注入：本地 CLI 路径上下文（远端宿主机自动过滤）与 MCP 服务指令段落
    std::weak_ptr<CliAccountService> weak_cli = cli_svc;
    std::weak_ptr<McpManagerService> weak_mcp = mcp_svc;
    std::weak_ptr<exec::WorldRegistry> weak_worlds = ctx.worldRegistryPtr();
    ctx.intercept<agent::SessionBootstrapContext>(
        [weak_cli, weak_mcp, weak_worlds](agent::SessionBootstrapContext& boot,
                                          const std::function<void()>& next) {
          bool is_remote = false;
          if (auto wr = weak_worlds.lock()) {
            if (auto w = wr->resolve(boot.session.session_id, boot.session.workspace_uri)) {
              is_remote = w->isRemote();
            }
          } else {
            is_remote = boot.session.workspace_uri.starts_with("ssh://");
          }

          if (auto cli = weak_cli.lock()) {
            for (auto& item : cli->buildRuntimeContextEntries(is_remote)) {
              boot.extra_items.push_back(std::move(item));
            }
          }
          if (auto mcp = weak_mcp.lock()) {
            for (auto& item : mcp->buildPromptSections()) {
              boot.extra_items.push_back(std::move(item));
            }
          }
          next();
        });

    // 启动时装载并连接初始自定义 MCP 服务器（即便 connectors 标签页关闭亦保持运行）
    if (!initial_servers_.empty()) {
      if (auto r = mcp_svc->reconcileUserServers(initial_servers_); !r) {
        DSH_LOG_WARN("connector-runtime",
                     "Initial MCP server reconcile failed: " + r.error().message);
      }
    }

    return Result<void>::success();
  }

private:
  std::vector<compat::McpServerConfig> initial_servers_;
  std::vector<std::string> upstream_urls_;
  int64_t upstream_timeout_ms_ = UpstreamSkillsService::kDefaultTimeoutMs;
};

}  // namespace

void registerConnectorRuntimePlugin(PluginManager& mgr, const compat::NativeUiConfig& initial_cfg) {
  PluginManifest m;
  m.id = "connector-runtime";
  m.package_name = "@deepseek-ai/dsh-connector-runtime";
  m.name_zh = "连接器运行时底座";
  m.name_en = "Connector Runtime";
  m.desc_zh = "提供连接器账号注册表、CLI 账号运行时、上游技能托管、MCP 管理器与自定义 MCP 事务服务";
  m.desc_en =
      "Provides connector account registry, CLI account runtime, upstream skills, MCP manager, and "
      "custom MCP transaction service";
  m.icon = "puzzle";
  m.default_enabled = true;
  m.listed_by_default = false;
  m.hidden_from_manager = true;
  m.declared_components = {
      {"service", "connector-account", "Unified connector account registry", true, false,
       "统一连接器账号注册表"},
      {"service", "cli-account", "Managed CLI connector account runtime", true, false,
       "CLI 连接器账号与路径上下文运行时"},
      {"service", "upstream-skills", "Pinned GitHub upstream skills fetcher", true, false,
       "上游技能归档校验与托管服务"},
      {"service", "mcp-manager", "Managed & custom MCP servers runtime", true, false,
       "托管与自定义 MCP 服务器统一运行时"},
      {"service", "connectors-service", "Transactional custom MCP configuration & import service",
       true, false, "自定义 MCP 事务配置与导入服务"},
  };

  std::vector<std::string> upstream_urls;
  int64_t upstream_timeout_ms = UpstreamSkillsService::kDefaultTimeoutMs;
  extractUpstreamSkillsDefaults(initial_cfg, upstream_urls, upstream_timeout_ms);
  auto servers = initial_cfg.mcp_servers;

  mgr.registerBuiltin(std::move(m),
                      [servers = std::move(servers), urls = std::move(upstream_urls),
                       timeout_ms = upstream_timeout_ms]() {
                        return std::make_unique<ConnectorRuntimeBuiltinPlugin>(
                            servers, urls, timeout_ms);
                      });
}

}  // namespace dsh::plugin
