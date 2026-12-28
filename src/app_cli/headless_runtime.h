#pragma once

#include "account/deepseek_account.h"
#include "agent/agent_loop.h"
#include "agent/multi/schedule_service.h"
#include "agent/multi/session_turn_pump.h"
#include "agent/preset_registry.h"
#include "agent/session_manager.h"
#include "agent/workspace/workspace_registry.h"
#include "base/event_bus.h"
#include "base/result.h"
#include "base/thread_pool.h"
#include "compat/attachments.h"
#include "compat/config_store.h"
#include "compat/credentials.h"
#include "compat/paths.h"
#include "compat/session_store.h"
#include "exec/runtime/job_manager.h"
#include "exec/tools/builtin_tools.h"
#include "exec/tools/office_tools.h"
#include "exec/world/local_world.h"
#include "exec/world/observed_files.h"
#include "exec/world/world_registry.h"
#include "llm/provider.h"
#include "net/http_transport.h"
#include "plugin/builtins/builtin_plugins.h"
#include "plugin/plugin_manager.h"

#include <filesystem>
#include <memory>

namespace dsh::cli {

// Headless / SDK / ACP 共享的无头运行时装配上下文（按严格无环依赖顺序启停）
struct HeadlessRuntimeContext {
  std::filesystem::path home;
  std::shared_ptr<compat::ConfigStore> config_store;
  compat::NativeUiConfig cfg;
  std::shared_ptr<compat::CredentialStore> creds;
  std::shared_ptr<net::IHttpTransport> http;
  std::shared_ptr<account::DeepSeekAccountService> account;
  std::shared_ptr<compat::SessionStore> session_store;
  std::shared_ptr<compat::AttachmentStore> attachment_store;
  std::shared_ptr<llm::ProviderRegistry> providers;
  std::shared_ptr<EventBus> bus;
  std::shared_ptr<agent::ToolRegistry> tools;
  std::shared_ptr<agent::SlashCommandRegistry> slash_commands;
  std::shared_ptr<exec::WorldRegistry> worlds;
  std::shared_ptr<agent::WorkspaceRegistry> workspace_registry;
  std::shared_ptr<agent::SessionManager> session_mgr;
  ThreadPool pool{6};
  std::shared_ptr<agent::SessionTurnPump> turn_pump;
  std::shared_ptr<agent::ScheduleService> schedule_svc;
  std::unique_ptr<plugin::PluginManager> plugin_mgr;
  Subscription session_disposed_sub;
  bool shut_down = false;

  Result<void> boot(const std::filesystem::path& initial_cwd,
                    agent::SandboxMode initial_sandbox);
  void shutdown();

  ~HeadlessRuntimeContext() { shutdown(); }
};

}  // namespace dsh::cli
