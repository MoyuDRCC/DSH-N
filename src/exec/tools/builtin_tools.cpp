#include "exec/tools/builtin_tools.h"
#include "exec/tools/extra_workspace_tools.h"
#include "exec/tools/tool_registrars.h"

#include "exec/ptc/ptc_js_runtime.h"

namespace dsh::exec {

void registerBuiltinTools(agent::ToolRegistry& registry,
                           std::shared_ptr<agent::IExecutionWorld> world,
                          std::shared_ptr<net::IHttpTransport> http_transport,
                          std::shared_ptr<agent::ScheduleService> schedule_service,
                          std::shared_ptr<agent::SessionManager> session_manager,
                          std::shared_ptr<WorldRegistry> world_registry) {
  BuiltinToolDeps deps;
  deps.default_world = std::move(world);
  deps.http_transport = std::move(http_transport);
  deps.schedule_service = std::move(schedule_service);
  deps.session_manager = std::move(session_manager);
  deps.world_registry = std::move(world_registry);
  registerBuiltinTools(registry, deps);
}

void registerBuiltinTools(agent::ToolRegistry& registry,
                          std::shared_ptr<agent::IExecutionWorld> world,
                          std::shared_ptr<net::IHttpTransport> http_transport,
                          std::shared_ptr<agent::ScheduleService> schedule_service,
                          std::shared_ptr<agent::SessionManager> session_manager) {
  registerBuiltinTools(registry, std::move(world), std::move(http_transport),
                       std::move(schedule_service), std::move(session_manager), nullptr);
}

void registerBuiltinTools(agent::ToolRegistry& registry,
                          std::shared_ptr<agent::IExecutionWorld> world,
                          std::shared_ptr<net::IHttpTransport> http_transport) {
  registerBuiltinTools(registry, std::move(world), std::move(http_transport), nullptr, nullptr, nullptr);
}

void registerBuiltinTools(agent::ToolRegistry& registry, const BuiltinToolDeps& deps) {
  detail::registerFsAndSearchTools(registry, deps.default_world);
  detail::registerShellAndJobTools(registry, deps.default_world);
  registry.registerTool(makeWebFetchTool(deps.http_transport));
  detail::registerInteractionAndWorkflowTools(registry, deps);
  detail::registerGoalAndScheduleTools(registry, deps);
  detail::registerPresentTool(registry, deps.default_world);
  detail::registerOfficeTools(registry, deps.default_world);
  registry.registerTool(detail::makeStrReplaceEditorTool(deps.default_world));
  registry.registerTool(detail::makeWorkspaceDependenciesTool(deps.default_world));
  detail::registerHostTools(registry, deps.world_registry, deps.session_manager);
  registry.setPtcRuntime(makeQuickJsPtcRuntime());
}

}  // namespace dsh::exec
