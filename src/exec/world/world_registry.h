#pragma once

#include "agent/execution_world.h"

#include <functional>
#include <memory>
#include <shared_mutex>
#include <string>
#include <string_view>
#include <unordered_map>

namespace dsh::exec {

using WorldProvider =
    std::function<Result<std::shared_ptr<agent::IExecutionWorld>>(std::string_view uri_or_path, agent::SandboxMode mode)>;

// 会话级执行世界注册表：
// 1. 支持按 URI scheme（如 "worktree://"、"ssh://"）注册插件世界构造器；
// 2. 支持单个会话在运行期动态切换绑定的隔离世界（如 enter_worktree / exit_worktree）；
// 3. 默认回退为以会话工作区目录构造的隔离 LocalWorld，避免多会话并发串台。
class WorldRegistry {
public:
  explicit WorldRegistry(agent::SandboxMode default_mode = agent::SandboxMode::WorkspaceWrite);

  agent::SandboxMode defaultSandboxMode() const noexcept;
  void setDefaultSandboxMode(agent::SandboxMode mode);
  void addAdditionalWritableRoot(std::filesystem::path dir);

  void registerProvider(std::string scheme, WorldProvider provider);
  void unregisterProvider(std::string_view scheme);

  // 为指定会话绑定/解绑覆盖执行世界（如进入或退出 Git Worktree）
  void bindSessionWorld(std::string session_id, std::shared_ptr<agent::IExecutionWorld> world);
  void unbindSessionWorld(std::string_view session_id);
  std::shared_ptr<agent::IExecutionWorld> findSessionWorld(std::string_view session_id) const;

  // 解析目标会话的当前有效执行世界（可由调用方传入会话级权威 SandboxMode，避免多会话同工作区串台）
  std::shared_ptr<agent::IExecutionWorld> resolve(std::string_view session_id,
                                           std::string_view workspace_uri) const;
  std::shared_ptr<agent::IExecutionWorld> resolveForMode(std::string_view session_id,
                                                  std::string_view workspace_uri,
                                                  agent::SandboxMode mode) const;

private:
  mutable std::shared_mutex mu_;
  agent::SandboxMode default_mode_ = agent::SandboxMode::WorkspaceWrite;
  std::vector<std::filesystem::path> additional_writable_roots_;
  std::unordered_map<std::string, WorldProvider> providers_;
  mutable std::unordered_map<std::string, std::shared_ptr<agent::IExecutionWorld>> session_worlds_;
  // 隐式按会话隔离的本地世界克隆；与显式 bindSessionWorld 分开，findSessionWorld 只反映显式绑定。
  mutable std::unordered_map<std::string, std::shared_ptr<agent::IExecutionWorld>> session_local_worlds_;
  mutable std::unordered_map<std::string, std::shared_ptr<agent::IExecutionWorld>> local_cache_;
};

}  // namespace dsh::exec
