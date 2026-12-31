#pragma once

#include "agent/multi/async_agents.h"
#include "agent/multi/team_service.h"
#include "plugin/plugin_context.h"

#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace dsh::plugin {

struct SubagentMountConfig {
  int max_depth = 1;
  size_t max_active = 8;
  std::string default_model;
  bool allow_model_selection = false;
  std::vector<std::string> allowed_models;
  // 缺省=旧配置：开启模型选择时仅授权 allowed_models；显式设置后按 default_model 与父路由扩展授权范围
  std::optional<bool> allow_parent_model;
  // 非空时才对模型暴露 agent_preset 并把选择限制在这些预设 ID 内；空=不暴露并保持原默认行为
  std::vector<std::string> allowed_agent_presets;
  // 仅本地 spawn 的默认预设：显式 agent_preset 缺失时使用，留空则继承父预设；fork 不受影响
  std::string default_agent_preset;
  bool allow_fork = true;
  size_t team_max_tasks = 256;
  bool team_default_enabled = false;
};

// 开启模型选择时本次委派实际授权的路由集合（provider/model，已去重）
struct SubagentModelRouteAuthorization {
  std::vector<std::string> routes;
  // 非空表示配置无效（INVALID_MODEL_SELECTION_SETTINGS），调用方必须 fail-closed
  std::string error;
};

// 按 Host 模型选择设置为指定父路由计算授权路由；allow_parent_model 缺省时保留旧语义
SubagentModelRouteAuthorization collectAuthorizedSubagentRoutes(const SubagentMountConfig& cfg,
                                                                 std::string_view parent_provider,
                                                                 std::string_view parent_model);

// 委派的显式路由是否落在授权集合内（模型发现与 spawn 校验共用同一规则）
bool isSubagentRouteAuthorized(const SubagentModelRouteAuthorization& auth,
                               std::string_view provider, std::string_view model);

// 挂载多智能体委派、异步控制与共享任务板工具集（实现于 agent_team_tools.cpp）
void mountMultiAgentAndGoalTools(PluginContext& ctx,
                                 std::shared_ptr<agent::AsyncAgentRegistry>& out_async_reg,
                                 std::shared_ptr<agent::TeamService>& out_team_svc,
                                 const SubagentMountConfig& cfg);

}  // namespace dsh::plugin
