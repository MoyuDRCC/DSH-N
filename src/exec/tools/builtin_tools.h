#pragma once

#include "agent/execution_world.h"
#include "agent/tool.h"
#include "net/http_transport.h"

#include <memory>

namespace dsh::agent {
class ScheduleService;
class SessionManager;
}  // namespace dsh::agent

namespace dsh::exec {

class WorldRegistry;

struct BuiltinToolDeps {
  std::shared_ptr<agent::IExecutionWorld> default_world;
  std::shared_ptr<net::IHttpTransport> http_transport;
  std::shared_ptr<agent::ScheduleService> schedule_service;
  std::shared_ptr<agent::SessionManager> session_manager;
  std::shared_ptr<WorldRegistry> world_registry;
};

// 向 ToolRegistry 注册核心内置工具集及 QuickJS-NG PTC 运行时
void registerBuiltinTools(agent::ToolRegistry& registry,
                          std::shared_ptr<agent::IExecutionWorld> world,
                          std::shared_ptr<net::IHttpTransport> http_transport,
                           std::shared_ptr<agent::ScheduleService> schedule_service,
                           std::shared_ptr<agent::SessionManager> session_manager,
                           std::shared_ptr<WorldRegistry> world_registry);
void registerBuiltinTools(agent::ToolRegistry& registry,
                          std::shared_ptr<agent::IExecutionWorld> world,
                          std::shared_ptr<net::IHttpTransport> http_transport,
                          std::shared_ptr<agent::ScheduleService> schedule_service,
                          std::shared_ptr<agent::SessionManager> session_manager);
void registerBuiltinTools(agent::ToolRegistry& registry,
                          std::shared_ptr<agent::IExecutionWorld> world,
                          std::shared_ptr<net::IHttpTransport> http_transport);

void registerBuiltinTools(agent::ToolRegistry& registry, const BuiltinToolDeps& deps);

// 全局 Shell 执行默认限制（由内置 shell 插件热更新）
struct ShellRuntimeLimits {
  int64_t default_timeout_ms = 120'000;
  size_t max_output_bytes = 65'536;
};
void setShellRuntimeLimits(ShellRuntimeLimits limits) noexcept;
ShellRuntimeLimits shellRuntimeLimits() noexcept;

// 创建带逐跳 SSRF 校验、UTF-8 编码归一化与结构化 HTML 提纯的 web_fetch 工具实例
std::shared_ptr<agent::ITool> makeWebFetchTool(std::shared_ptr<net::IHttpTransport> http_transport,
                                               bool block_private_ip = true,
                                               int timeout_ms = 30'000,
                                               size_t max_bytes = 512u * 1024u);

}  // namespace dsh::exec
