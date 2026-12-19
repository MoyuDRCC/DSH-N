#pragma once

#include "agent/ptc_runtime.h"
#include "agent/tool.h"
#include "plugin/desktop/cua/cua_runtime_hub.h"

#include <condition_variable>
#include <memory>
#include <mutex>
#include <stop_token>
#include <string>
#include <unordered_map>
#include <unordered_set>

namespace dsh::plugin::cua {

// cua_run_code 的独立持久 QuickJS 宿主：与主 run_code 分离 runtime，只允许 cua 子调用
class CuaProgramHost {
public:
  explicit CuaProgramHost(std::shared_ptr<CuaRuntimeHub> hub);
  ~CuaProgramHost();

  agent::ToolResult run(const agent::ToolExecutionContext& ctx, const nlohmann::json& args);
  void requestRelease(std::string_view session_id);
  void requestReleaseAll();
  void shutdown();
  // 当前仍登记为待释放的会话数量（成功释放后应回落；供诊断与回归测试）
  size_t knownSessionCount() const;

private:
  std::shared_ptr<std::mutex> lockForSession(std::string_view session_id);

  std::shared_ptr<CuaRuntimeHub> hub_;
  std::shared_ptr<agent::IPtcRuntime> runtime_;
  mutable std::mutex mu_;
  struct RunState {
    std::shared_ptr<std::stop_source> stop;
  };
  std::unordered_map<std::string, RunState> runs_;
  std::unordered_map<std::string, std::weak_ptr<std::mutex>> session_locks_;
  std::unordered_set<std::string> known_sessions_;
  std::condition_variable runs_cv_;
  int active_runs_ = 0;
  bool shut_down_ = false;
};

}  // namespace dsh::plugin::cua
