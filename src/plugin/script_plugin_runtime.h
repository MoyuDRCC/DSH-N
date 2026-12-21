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
#include <chrono>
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
#include <unordered_map>
#include <unordered_set>
#include <vector>

struct JSRuntime;
struct JSContext;

namespace dsh::plugin {

// 基于 quickjs-ng 的内置沙箱脚本插件运行时（runtime.type = "script"）：
// - 单线程 Actor 模型独占 JSRuntime/JSContext，所有外部调用与宿主异步回调均通过队列串行进入；
// - 施加 32MB 内存上限、512KB 栈上限及单次调用 1000ms 字节码回边死循环硬中断；
// - dsh.host.* 全部返回异步 Promise，由宿主线程池执行后投回 Actor 结算，绝不阻塞脚本事件循环。
class ScriptPluginRuntime final : public IExternalPluginRuntime,
                                  public std::enable_shared_from_this<ScriptPluginRuntime> {
public:
  struct LaunchSpec {
    std::string plugin_id;
    std::filesystem::path bundle_dir;
    std::filesystem::path data_dir;
    std::filesystem::path dsh_home;
    std::filesystem::path entry_path;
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

  static constexpr size_t kMemoryLimitBytes = 32u * 1024u * 1024u;
  static constexpr size_t kMaxStackBytes = 512u * 1024u;
  static constexpr int64_t kDefaultTickLimitMs = 1'000;
  static constexpr int64_t kDefaultRequestTimeoutMs = 30'000;

  ScriptPluginRuntime(LaunchSpec spec, HostDeps deps);
  ~ScriptPluginRuntime() override;

  ScriptPluginRuntime(const ScriptPluginRuntime&) = delete;
  ScriptPluginRuntime& operator=(const ScriptPluginRuntime&) = delete;

  // 启动 Actor 线程并加载执行入口脚本（返回语法错误或顶层异常）
  Result<void> start(std::stop_token stop = {});

  // IExternalPluginRuntime 接口实现
  Result<nlohmann::json> invokeUiMethod(std::string_view method,
                                        const nlohmann::json& params,
                                        std::stop_token stop) override;
  void notifyUiContext(bool dark_theme, bool english) override;
  void notifySlotAction(std::string_view slot,
                        std::string_view action,
                        const nlohmann::json& payload) override;
  void notifyHostEvent(std::string_view topic, const nlohmann::json& payload) override;
  void notifySessionEvent(const std::string& session_id,
                          const std::string& cwd,
                          const compat::SessionEvent& ev) override;
  bool notifyConfigChanged(const nlohmann::json& new_config) override;
  Result<nlohmann::json> invokeHook(std::string_view hook_name,
                                    const nlohmann::json& payload,
                                    std::stop_token stop,
                                    int64_t timeout_ms = 3'000) override;
  Result<nlohmann::json> invokeCommand(std::string_view command_name,
                                       const nlohmann::json& args_payload,
                                       std::stop_token stop) override;
  // React Slot Surface 的 storeAction 回传：在插件 Actor 内执行 defineStore 的 action 并 store_sync
  Result<nlohmann::json> dispatchStoreAction(std::string_view seat_id,
                                             std::string_view action,
                                             const nlohmann::json& payload,
                                             std::stop_token stop) override;

  // 供 ScriptMcpToolAdapter 转发工具执行
  Result<std::string> callTool(std::string_view tool_name,
                               const nlohmann::json& arguments,
                               std::stop_token stop);

  std::string recentLogs() const override;
  std::stop_token runtimeStopToken() const override { return runtime_stop_src_.get_token(); }
  void shutdown() override;

private:
  struct ActorImpl;
  struct PendingRequest {
    std::mutex mu;
    std::condition_variable cv;
    bool done = false;
    Result<nlohmann::json> result = nlohmann::json::object();

    void complete(Result<nlohmann::json> r) {
      {
        std::scoped_lock lk(mu);
        if (done) return;
        done = true;
        result = std::move(r);
      }
      cv.notify_all();
    }
  };

  void postActorTask(std::function<void(ActorImpl&)> fn);
  void appendLog(std::string_view level, std::string_view text);
  void unregisterMountedTools();
  Result<nlohmann::json> awaitActorRequest(const std::shared_ptr<PendingRequest>& req,
                                           std::stop_token stop,
                                           int64_t timeout_ms);
  void actorThreadMain(std::shared_ptr<PendingRequest> init_req);
  void emitSubscribedInitialSnapshots();

  LaunchSpec spec_;
  HostDeps deps_;

  std::unique_ptr<ThreadPool> owned_pool_;
  std::stop_source runtime_stop_src_;
  std::atomic<bool> started_{false};
  std::atomic<bool> stopping_{false};

  std::mutex queue_mu_;
  std::condition_variable queue_cv_;
  std::deque<std::function<void(ActorImpl&)>> queue_;
  std::thread actor_thread_;

  mutable std::mutex tools_mu_;
  std::vector<std::string> mounted_tool_names_;

  mutable std::mutex log_mu_;
  std::string log_ring_;
};

}  // namespace dsh::plugin
