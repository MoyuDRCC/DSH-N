#pragma once

#include "agent/multi/schedule_service.h"
#include "agent/session_manager.h"
#include "exec/tools/builtin_tools.h"

namespace dsh::exec::detail {

void registerFsAndSearchTools(agent::ToolRegistry& registry,
                              std::shared_ptr<agent::IExecutionWorld> default_world);

void registerShellAndJobTools(agent::ToolRegistry& registry,
                              std::shared_ptr<agent::IExecutionWorld> default_world);

void registerInteractionAndWorkflowTools(agent::ToolRegistry& registry,
                                         const BuiltinToolDeps& deps);

void registerGoalAndScheduleTools(agent::ToolRegistry& registry,
                                  const BuiltinToolDeps& deps);

void registerPresentTool(agent::ToolRegistry& registry,
                         std::shared_ptr<agent::IExecutionWorld> default_world);

void registerHostTools(agent::ToolRegistry& registry,
                       std::shared_ptr<WorldRegistry> worlds,
                       std::weak_ptr<agent::SessionManager> sessions);

void registerOfficeTools(agent::ToolRegistry& registry,
                         std::shared_ptr<agent::IExecutionWorld> default_world);

}  // namespace dsh::exec::detail
