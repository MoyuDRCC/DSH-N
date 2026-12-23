#include "plugin/builtins/subagent_mount.h"

#include "agent/multi/async_agents.h"
#include "agent/multi/subagent.h"
#include "agent/multi/team_service.h"
#include "agent/preset_registry.h"
#include "agent/surface.h"
#include "base/crypto.h"
#include "base/utf.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <mutex>
#include <sstream>

#include <memory>
#include <mutex>
#include <utility>

namespace dsh::plugin::agent_team_detail {

// 热更新共享配置槽：修改子智能体设置时原地生效，不中断运行中的子智能体或 LSP 会话
class SubagentLiveState {
public:
  explicit SubagentLiveState(SubagentMountConfig initial) : cfg_(std::move(initial)) {}

  void update(SubagentMountConfig next) {
    std::scoped_lock lk(mu_);
    cfg_ = std::move(next);
  }

  SubagentMountConfig snapshot() const {
    std::scoped_lock lk(mu_);
    return cfg_;
  }

  int maxDepth() const {
    std::scoped_lock lk(mu_);
    return cfg_.max_depth;
  }

  size_t maxActive() const {
    std::scoped_lock lk(mu_);
    return std::max<size_t>(1, cfg_.max_active);
  }

private:
  mutable std::mutex mu_;
  SubagentMountConfig cfg_;
};

void registerAgentMessagingTools(PluginContext& ctx,
                                std::shared_ptr<agent::SessionManager> smgr,
                                std::shared_ptr<agent::AsyncAgentRegistry> reg,
                                std::shared_ptr<SubagentLiveState> state);
void registerAgentTeamTaskTools(PluginContext& ctx,
                                std::shared_ptr<agent::TeamService> svc,
                                std::shared_ptr<agent::AsyncAgentRegistry> reg);

}  // namespace dsh::plugin::agent_team_detail
