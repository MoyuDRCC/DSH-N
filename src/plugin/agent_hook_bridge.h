#pragma once

#include "plugin/plugin_context.h"
#include "plugin/services/external_plugin_service.h"

#include <atomic>
#include <memory>
#include <string>
#include <vector>

namespace dsh::plugin {

// 外部插件 Agent Hook 桥接器：
// - 将外部运行时（C++ Native 或 QuickJS Script）桥接到 EventBus::intercept 瀑布流；
// - 强制单次 3 秒硬超时与连续 3 次失败自动熔断，防止异常插件阻塞对话轮次；
// - 严格保护前缀 KV Cache：step.prepare 仅允许尾部追加 tail_reminders / injected_user_messages，
//   tool.pre_execute 仅允许通过 propose 单调升级审批等级（绝不降级放行）。
class AgentHookBridge {
public:
  static constexpr int64_t kHookTimeoutMs = 3'000;
  static constexpr int kCircuitBreakerThreshold = 3;

  // 为声明了 agent_hooks 能力的外部插件挂载指定的 Agent 钩子列表
  static void install(PluginContext& ctx,
                      std::shared_ptr<IExternalPluginRuntime> runtime,
                      const std::vector<std::string>& hook_names);
};

}  // namespace dsh::plugin
