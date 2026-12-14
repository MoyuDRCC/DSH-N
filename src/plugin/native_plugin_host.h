#pragma once

#include "agent/tool.h"
#include "base/event_bus.h"
#include "base/result.h"
#include "base/thread_pool.h"
#include "compat/session_types.h"
#include "plugin/plugin_context.h"
#include "plugin/services/external_plugin_service.h"

#include <nlohmann/json.hpp>

#include <atomic>
#include <condition_variable>
#include <deque>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <stop_token>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_set>
#include <vector>

namespace dsh::proto::rpc {
class JsonRpcPeer;
class StdioFrameChannel;
}  // namespace dsh::proto::rpc

namespace dsh::plugin {

// 原生 C++ 插件全双工子进程托管器：
// - 基于 StdioFrameChannel + JsonRpcPeer 实现单通道全双工 JSON-RPC 2.0；
// - 独立捕获 stderr 环形缓冲用于崩溃诊断；
// - 支持 MCP 工具挂载与组件登记、UI 方法转发、实时会话事件推送与受控反向宿主调用。
class NativePluginClient final : public IExternalPluginRuntime,
                                 public std::enable_shared_from_this<NativePluginClient> {
public:
  struct LaunchSpec {
    std::string plugin_id;
    std::filesystem::path bundle_dir;
    std::filesystem::path data_dir;
    std::filesystem::path dsh_home;
    std::filesystem::path binary_path;
    std::vector<std::string> args;
    std::vector<std::pair<std::string, std::string>> env;
    nlohmann::json initial_config = nlohmann::json::object();
    std::unordered_set<std::string> capabilities;
    std::unordered_set<std::string> subscribe_events;
    std::unordered_set<std::string> disabled_tools;
    bool dark_theme = false;
    bool english = false;
  };

  struct HostDeps {
    std::shared_ptr<EventBus> bus;
    std::shared_ptr<agent::ToolRegistry> tools;
    std::shared_ptr<ServiceRegistry> services;
    std::shared_ptr<agent::SessionManager> session_mgr;
    ThreadPool* pool = nullptr;
    std::function<void(PluginComponentInfo)> record_component;
    std::function<void(std::string)> on_runtime_error;
  };

  NativePluginClient(LaunchSpec spec, HostDeps deps);
  ~NativePluginClient() override;

  NativePluginClient(const NativePluginClient&) = delete;
  NativePluginClient& operator=(const NativePluginClient&) = delete;

  // 确保子进程已启动并完成 initialize / tools/list 握手（支持 eager 与 on_demand 懒拉起）
  Result<void> ensureStarted(std::stop_token stop = {});

  // INativePluginEndpoint：供统一 UI 网关转发前端 window.dsh.invoke 调用
  Result<nlohmann::json> invokeUiMethod(std::string_view method,
                                        const nlohmann::json& params,
                                        std::stop_token stop) override;

  // 推送宿主主题与语言变化
  void notifyUiContext(bool dark_theme, bool english) override;

  // 单向投递原生槽位交互事件（异步入队写管道，避免嵌套等待死锁）
  void notifySlotAction(std::string_view slot,
                        std::string_view action,
                        const nlohmann::json& payload) override;

  // 单向投递宿主状态变更事件（按 subscribe_events 过滤）
  void notifyHostEvent(std::string_view topic, const nlohmann::json& payload) override;

  // 推送实时会话事件（非阻塞入队写管道）
  void notifySessionEvent(const std::string& session_id,
                          const std::string& cwd,
                          const compat::SessionEvent& ev) override;

  // 热推送配置变更（返回 true 表示已投递无需重启进程）
  bool notifyConfigChanged(const nlohmann::json& new_config) override;

  // 调用外部插件 Agent Hook（带严格超时）
  Result<nlohmann::json> invokeHook(std::string_view hook_name,
                                    const nlohmann::json& payload,
                                    std::stop_token stop,
                                    int64_t timeout_ms = 3'000) override;

  // 调用外部插件动态斜杠指令
  Result<nlohmann::json> invokeCommand(std::string_view command_name,
                                       const nlohmann::json& args_payload,
                                       std::stop_token stop) override;

  // 调用远程 MCP 工具（供 NativeMcpToolAdapter 使用）
  Result<std::string> callTool(std::string_view tool_name,
                               const nlohmann::json& arguments,
                               std::stop_token stop);

  // 优雅停机并排空读线程与子进程句柄
  void shutdown() override;

  std::string recentStderr() const;
  std::string recentLogs() const override { return recentStderr(); }
  std::stop_token runtimeStopToken() const override { return runtime_stop_src_.get_token(); }

private:
  struct ProcessHandles;

  Result<void> spawnProcessLocked();
  void appendStderrChunk(std::string_view chunk);
  nlohmann::json handleInboundRequest(std::string_view method,
                                      const nlohmann::json& params,
                                      std::stop_token stop);
  void handleInboundNotification(std::string_view method, const nlohmann::json& params);
  void unregisterMountedTools();
  void teardownInstanceLocked(std::unique_lock<std::mutex>& lk, bool graceful_rpc);
  static void closeProcessHandles(const std::shared_ptr<ProcessHandles>& proc, bool force_kill);
  bool hasCapability(std::string_view cap) const noexcept;

  LaunchSpec spec_;
  HostDeps deps_;

  mutable std::mutex start_mu_;
  bool started_ = false;
  std::atomic<bool> stopping_{false};
  std::atomic<bool> crashed_{false};

  std::unique_ptr<ThreadPool> owned_pool_;
  std::shared_ptr<ProcessHandles> proc_;
  std::shared_ptr<proto::rpc::StdioFrameChannel> channel_;
  std::shared_ptr<proto::rpc::JsonRpcPeer> peer_;
  std::thread reader_thread_;
  std::thread stderr_thread_;
  std::thread event_thread_;

  struct QueuedNotice {
    std::string method;
    nlohmann::json payload;
    bool droppable = false;
  };

  void enqueueNotice(std::string method, nlohmann::json payload, bool droppable);
  void emitSubscribedInitialSnapshots();

  std::mutex event_mu_;
  std::condition_variable event_cv_;
  std::deque<QueuedNotice> event_queue_;
  std::stop_source runtime_stop_src_;

  mutable std::mutex stderr_mu_;
  std::string stderr_ring_;

  mutable std::mutex tools_mu_;
  std::vector<std::string> mounted_tool_names_;
};

}  // namespace dsh::plugin
