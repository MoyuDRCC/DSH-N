#include "app_cli/cli_commands.h"
#include "app_cli/headless_runtime.h"

#include "base/log.h"
#include "plugin/services/mcp_manager_service.h"
#include "proto/rpc/acp_server.h"
#include "proto/rpc/jsonrpc_peer.h"
#include "proto/rpc/sdk_server.h"
#include "proto/rpc/stdio_frame_channel.h"

#include <filesystem>
#include <iostream>
#include <mutex>
#include <string>
#include <string_view>

namespace dsh::cli {

Result<void> HeadlessRuntimeContext::boot(const std::filesystem::path& initial_cwd,
                                          agent::SandboxMode initial_sandbox) {
  home = compat::resolveDshHome();
  config_store = std::make_shared<compat::ConfigStore>(home);
  auto cfg_res = config_store->load();
  if (!cfg_res) return cfg_res.error();
  cfg = std::move(cfg_res.value());
  agent::AgentPresetRegistry::shared().reloadUserPresets(home);

  creds = std::make_shared<compat::CredentialStore>(home);
  http = std::shared_ptr<net::IHttpTransport>(net::createDefaultHttpTransport());
  account = std::make_shared<account::DeepSeekAccountService>(http, creds);
  session_store = std::make_shared<compat::SessionStore>(home / "sessions");
  attachment_store = std::make_shared<compat::AttachmentStore>(home);
  providers = std::make_shared<llm::ProviderRegistry>(
      http, creds, account, attachment_store, home);
  providers->loadFromConfig(cfg);

  bus = std::make_shared<EventBus>();
  tools = std::make_shared<agent::ToolRegistry>();
  slash_commands = std::make_shared<agent::SlashCommandRegistry>();
  worlds = std::make_shared<exec::WorldRegistry>(initial_sandbox);
  workspace_registry = std::make_shared<agent::WorkspaceRegistry>(home);
  if (auto ws_open = workspace_registry->open(); !ws_open) return ws_open.error();

  session_mgr = std::make_shared<agent::SessionManager>(
      session_store, providers, tools, attachment_store, bus, 4);
  {
    agent::AgentOptions def_opts;
    def_opts.workspace_registry = workspace_registry;
    session_mgr->setDefaultAgentOptions(std::move(def_opts));
  }
  session_mgr->setWorldResolver(
      [w = worlds, smgr_w = std::weak_ptr<agent::SessionManager>(session_mgr)](
          std::string_view sid, std::string_view ws) {
        if (auto sm = smgr_w.lock()) {
          if (auto live = sm->findLiveSession(sid)) {
            return w->resolveForMode(sid, ws, live->sandboxMode());
          }
        }
        return w->resolve(sid, ws);
      });

  turn_pump = std::make_shared<agent::SessionTurnPump>(session_mgr, bus, pool);
  session_mgr->setWakeupDriver(turn_pump);
  schedule_svc = std::make_shared<agent::ScheduleService>(home / "storages", bus);
  schedule_svc->bindWakeupDriver(turn_pump);

  auto default_world = std::make_shared<exec::LocalWorld>(initial_cwd, initial_sandbox);
  exec::registerBuiltinTools(*tools, default_world, http, schedule_svc, session_mgr, worlds);

  plugin::PluginHostServices phost;
  phost.dsh_home = home;
  phost.bus = bus;
  phost.tools = tools;
  phost.slash_commands = slash_commands;
  phost.worlds = worlds;
  phost.session_mgr = session_mgr;
  phost.session_store = session_store;
  phost.cred_store = creds;
  phost.config_store = config_store;
  phost.providers = providers;
  phost.http = http;
  phost.thread_pool = &pool;
  plugin_mgr = std::make_unique<plugin::PluginManager>(std::move(phost));
  plugin::registerHeadlessBuiltinPlugins(*plugin_mgr, cfg);
  plugin_mgr->discoverBundles();
  plugin_mgr->applySavedStates(cfg.plugins);
  plugin_mgr->startAll();

  exec::BackgroundJobManager::shared().setCompletionNotifier(
      [&p = pool, pump = std::weak_ptr<agent::SessionTurnPump>(turn_pump)](
          const exec::JobView& job) {
        p.post([pump, job]() {
          if (auto sp = pump.lock()) {
            sp->notifyBackgroundJobExited(
                job.session_id, job.job_id, job.exit_code, job.description, job.combined_output_preview);
          }
        });
      });
  exec::BackgroundJobManager::shared().setOutputReadHook(
      [pump = std::weak_ptr<agent::SessionTurnPump>(turn_pump)](
          std::string_view sid, std::string_view jid, bool settled) {
        if (auto sp = pump.lock()) {
          sp->onJobOutputRead(sid, jid, settled);
        }
      });
  session_disposed_sub = bus->subscribe<agent::SessionDisposedNotice>(
      [h = home](const agent::SessionDisposedNotice& ev) {
        exec::ObservedFileTracker::shared().clearSession(ev.session_id);
        exec::BackgroundJobManager::shared().killSessionJobs(ev.session_id);
        exec::purgeOfficeOutputsForSession(h, ev.session_id);
      });
  return {};
}

void HeadlessRuntimeContext::shutdown() {
  if (shut_down) return;
  shut_down = true;
  session_disposed_sub.reset();
  if (schedule_svc) schedule_svc->stop();
  if (turn_pump) turn_pump->stop();
  exec::BackgroundJobManager::shared().setCompletionNotifier(nullptr);
  exec::BackgroundJobManager::shared().setOutputReadHook(nullptr);
  exec::BackgroundJobManager::shared().shutdownAll();
  if (plugin_mgr) plugin_mgr->shutdownAll();
  pool.shutdown();
}

int cmdSdkServer(int /*argc*/, char** /*argv*/) {
  proto::rpc::StdioFrameChannel::hardenProcessStdioForRpc();
  log::Config log_cfg;
  log_cfg.min_level = log::Level::Warn;
  log_cfg.stderr_enabled = true;
  log::configure(log_cfg);

  HeadlessRuntimeContext rt;
  if (auto br = rt.boot(std::filesystem::current_path(), agent::SandboxMode::WorkspaceWrite); !br) {
    std::cerr << "dsh: SDK runtime boot failed: " << br.error().message << '\n';
    return 1;
  }
  rt.schedule_svc->loadFromDisk();

  auto channel = std::make_shared<proto::rpc::StdioFrameChannel>();
  proto::rpc::JsonRpcPeer peer(channel, rt.pool);

  proto::rpc::SdkServerDeps deps;
  deps.dsh_home = rt.home;
  deps.session_store = rt.session_store;
  deps.attachment_store = rt.attachment_store;
  deps.providers = rt.providers;
  deps.session_mgr = rt.session_mgr;
  deps.slash_commands = rt.slash_commands;
  deps.worlds = rt.worlds;
  deps.bus = rt.bus;
  deps.turn_pool = &rt.pool;
  deps.default_provider = rt.cfg.default_provider;
  deps.default_model = rt.cfg.default_model;
  deps.default_reasoning_effort = rt.cfg.default_reasoning_effort;
  deps.auto_compact_tokens = rt.cfg.auto_compact_tokens;
  deps.compaction_basic = rt.cfg.compaction_basic;
  deps.compaction_basic_valid = rt.cfg.compaction_basic_valid;
  deps.compaction_basic_error = rt.cfg.compaction_basic_error;
  deps.disable_progress_updates = rt.cfg.progress_updates_disabled;
  {
    auto def_opts = rt.session_mgr->defaultAgentOptions();
    def_opts.disable_progress_updates = rt.cfg.progress_updates_disabled;
    def_opts.include_harness_identity = rt.cfg.include_harness_identity;
    def_opts.include_runtime_context = rt.cfg.include_runtime_context;
    rt.session_mgr->setDefaultAgentOptions(std::move(def_opts));
  }

  struct McpSettleOnce {
    std::mutex mu;
    bool settled = false;
  };
  auto mcp_mgr = rt.plugin_mgr ? rt.plugin_mgr->services().get<plugin::McpManagerService>() : nullptr;
  auto settle_once = std::make_shared<McpSettleOnce>();

  proto::rpc::HarnessSdkServer server(std::move(deps), peer);
  peer.setRequestHandler([&server, mcp_mgr, settle_once](std::string_view method,
                                                         const nlohmann::json& params,
                                                         std::stop_token stop) {
    // 首次 prompt/query 前有界等待活跃 MCP 服务器收敛，确保首轮工具清单完整
    if (mcp_mgr && (method == "session/prompt" || method == "session/query")) {
      std::scoped_lock lk(settle_once->mu);
      if (!settle_once->settled) {
        (void)mcp_mgr->whenSettled(stop, 10'000);
        settle_once->settled = true;
      }
    }
    return server.handleRequest(method, params, stop);
  });

  peer.runReadLoop();
  peer.setRequestHandler(nullptr);
  peer.setNotificationHandler(nullptr);
  peer.close();
  server.shutdown();
  rt.shutdown();
  return 0;
}

int cmdAcpServer(int argc, char** argv) {
  proto::rpc::StdioFrameChannel::hardenProcessStdioForRpc();
  log::Config log_cfg;
  log_cfg.min_level = log::Level::Warn;
  log_cfg.stderr_enabled = true;
  log::configure(log_cfg);

  std::string cli_provider;
  std::string cli_model;
  for (int i = 1; i < argc; ++i) {
    const std::string_view arg = argv[i];
    if (arg == "--provider" && i + 1 < argc) cli_provider = argv[++i];
    else if (arg == "--model" && i + 1 < argc) cli_model = argv[++i];
  }

  HeadlessRuntimeContext rt;
  if (auto br = rt.boot(std::filesystem::current_path(), agent::SandboxMode::WorkspaceWrite); !br) {
    std::cerr << "dsh: ACP runtime boot failed: " << br.error().message << '\n';
    return 1;
  }
  const std::string acp_provider = cli_provider.empty() ? rt.cfg.default_provider : cli_provider;
  const std::string acp_model = cli_model.empty() ? rt.cfg.default_model : cli_model;
  {
    agent::AgentOptions def_opts;
    def_opts.selection.provider = acp_provider;
    def_opts.selection.model = acp_model;
    def_opts.selection.reasoning_effort = rt.cfg.default_reasoning_effort;
    if (auto mdef = rt.providers->findModelDefinition(acp_provider, acp_model)) {
      def_opts.selection.max_tokens = mdef->max_tokens;
    }
    if (rt.cfg.auto_compact_tokens > 0) {
      def_opts.context_gov.auto_compact_trigger_tokens = rt.cfg.auto_compact_tokens;
    }
    agent::applyCompactionBasicConfig(def_opts.context_gov, rt.cfg.compaction_basic, rt.cfg.compaction_basic_valid,
                                      rt.cfg.compaction_basic_error);
    def_opts.ui_locale = rt.cfg.language;
    def_opts.disable_progress_updates = rt.cfg.progress_updates_disabled;
    def_opts.include_harness_identity = rt.cfg.include_harness_identity;
    def_opts.include_runtime_context = rt.cfg.include_runtime_context;
    def_opts.workspace_registry = rt.workspace_registry;
    rt.session_mgr->setDefaultAgentOptions(std::move(def_opts));
  }
  rt.schedule_svc->loadFromDisk();

  auto channel = std::make_shared<proto::rpc::StdioFrameChannel>();
  proto::rpc::JsonRpcPeer peer(channel, rt.pool);

  proto::rpc::AcpServerDeps deps;
  deps.dsh_home = rt.home;
  deps.session_store = rt.session_store;
  deps.attachment_store = rt.attachment_store;
  deps.providers = rt.providers;
  deps.tools = rt.tools;
  deps.session_mgr = rt.session_mgr;
  deps.http = rt.http;
  deps.bus = rt.bus;
  deps.default_provider = acp_provider;
  deps.default_model = acp_model;
  deps.default_reasoning_effort = rt.cfg.default_reasoning_effort;
  deps.auto_compact_tokens = rt.cfg.auto_compact_tokens;
  deps.compaction_basic = rt.cfg.compaction_basic;
  deps.compaction_basic_valid = rt.cfg.compaction_basic_valid;
  deps.compaction_basic_error = rt.cfg.compaction_basic_error;
  deps.disable_progress_updates = rt.cfg.progress_updates_disabled;

  struct McpSettleOnce {
    std::mutex mu;
    bool settled = false;
  };
  auto mcp_mgr = rt.plugin_mgr ? rt.plugin_mgr->services().get<plugin::McpManagerService>() : nullptr;
  auto settle_once = std::make_shared<McpSettleOnce>();

  proto::rpc::AcpServer server(std::move(deps), peer);
  peer.setRequestHandler([&server, mcp_mgr, settle_once](std::string_view method,
                                                         const nlohmann::json& params,
                                                         std::stop_token stop) {
    // 首次 session/prompt 前有界等待活跃 MCP 服务器收敛，确保首轮工具清单完整
    if (mcp_mgr && method == "session/prompt") {
      std::scoped_lock lk(settle_once->mu);
      if (!settle_once->settled) {
        (void)mcp_mgr->whenSettled(stop, 10'000);
        settle_once->settled = true;
      }
    }
    return server.handleRequest(method, params, stop);
  });
  peer.setNotificationHandler([&server](std::string_view method, const nlohmann::json& params) {
    server.handleNotification(method, params);
  });

  peer.runReadLoop();
  peer.setRequestHandler(nullptr);
  peer.setNotificationHandler(nullptr);
  peer.close();
  server.shutdown();
  rt.shutdown();
  return 0;
}

int cmdProfileDispatch(int argc, char** argv) {
  if (argc < 2) return 2;
  int idx = 1;
  std::string profile;
  if (std::string_view(argv[1]) == "--profile") {
    if (argc < 3) {
      std::cerr << "dsh: error: --profile <name> is required\n";
      return 2;
    }
    profile = argv[2];
    idx = 3;
  } else {
    profile = argv[1];
    idx = 2;
  }

  if (profile == "sdk") {
    return cmdSdkServer(argc, argv);
  }
  if (profile == "acp") {
    return cmdAcpServer(argc, argv);
  }
  if (profile == "headless") {
    return cmdHeadlessRun(idx, argc, argv);
  }
  if (profile == "desktop") {
    std::cerr << "dsh: error: profile \"desktop\" is managed exclusively by the desktop application\n";
    return 2;
  }
  std::cerr << "dsh: error: unknown profile \"" << profile << "\" (supported: headless, sdk, acp)\n";
  return 2;
}

}  // namespace dsh::cli
