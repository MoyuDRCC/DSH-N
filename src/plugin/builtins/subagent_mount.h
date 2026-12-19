#pragma once

#include "agent/multi/async_agents.h"
#include "agent/multi/team_service.h"
#include "plugin/plugin_context.h"

#include <memory>
#include <string>
#include <vector>

namespace dsh::plugin {

struct SubagentMountConfig {
  int max_depth = 1;
  size_t max_active = 8;
  std::string default_model;
  bool allow_model_selection = false;
  std::vector<std::string> allowed_models;
  // 非空时才对模型暴露 agent_preset 并把选择限制在这些预设 ID 内；空=不暴露并保持原默认行为
  std::vector<std::string> allowed_agent_presets;
  // 仅本地 spawn 的默认预设：显式 agent_preset 缺失时使用，留空则继承父预设；fork 不受影响
  std::string default_agent_preset;
  bool allow_fork = true;
  size_t team_max_tasks = 256;
  bool team_default_enabled = false;
};

// 挂载多智能体委派、异步控制与共享任务板工具集（实现于 agent_team_tools.cpp）
void mountMultiAgentAndGoalTools(PluginContext& ctx,
                                 std::shared_ptr<agent::AsyncAgentRegistry>& out_async_reg,
                                 std::shared_ptr<agent::TeamService>& out_team_svc,
                                 const SubagentMountConfig& cfg);

}  // namespace dsh::plugin
