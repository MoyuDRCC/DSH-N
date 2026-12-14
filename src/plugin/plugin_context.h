#pragma once

#include "agent/agent_hooks.h"
#include "agent/session_manager.h"
#include "agent/tool.h"
#include "base/event_bus.h"
#include "base/result.h"
#include "base/thread_pool.h"
#include "compat/attachments.h"
#include "compat/config_store.h"
#include "compat/credentials.h"
#include "compat/session_store.h"
#include "exec/world/world_registry.h"
#include "llm/provider.h"
#include "net/http_transport.h"
#include "plugin/plugin_types.h"

#include <nlohmann/json.hpp>

#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <stop_token>
#include <string>
#include <string_view>
#include <typeindex>
#include <unordered_map>
#include <vector>

namespace dsh::plugin {

// RAII 资源作用域：插件停用时先广播取消信号，再严格按 LIFO 逆序执行全部清理回调
class PluginScope {
public:
  PluginScope() = default;
  ~PluginScope() { reset(); }

  PluginScope(const PluginScope&) = delete;
  PluginScope& operator=(const PluginScope&) = delete;

  void defer(std::function<void()> cleanup);
  void bind(Subscription sub);
  void recordComponent(PluginComponentInfo comp);
  std::vector<PluginComponentInfo> components() const;
  std::stop_token stopToken() const noexcept { return stop_src_.get_token(); }
  void reset() noexcept;

private:
  std::stop_source stop_src_;
  mutable std::mutex comp_mu_;
  std::vector<std::function<void()>> cleanups_;
  std::vector<PluginComponentInfo> components_;
};

// 线程安全的进程内类型化服务表（供插件间及桌面端 UiPluginHost 共享快照服务）
class ServiceRegistry {
public:
  template <typename ServiceT>
  void put(std::shared_ptr<ServiceT> svc) {
    std::unique_lock lk(mu_);
    services_[std::type_index(typeid(ServiceT))] = std::move(svc);
  }

  template <typename ServiceT>
  void remove() {
    std::unique_lock lk(mu_);
    services_.erase(std::type_index(typeid(ServiceT)));
  }

  template <typename ServiceT>
  std::shared_ptr<ServiceT> get() const {
    std::shared_lock lk(mu_);
    auto it = services_.find(std::type_index(typeid(ServiceT)));
    if (it == services_.end()) return nullptr;
    return std::static_pointer_cast<ServiceT>(it->second);
  }

private:
  mutable std::shared_mutex mu_;
  std::unordered_map<std::type_index, std::shared_ptr<void>> services_;
};

// 宿主基础设施聚合引用（无头核心层共享，零 UI 依赖）
struct PluginHostServices {
  std::filesystem::path dsh_home;
  std::shared_ptr<EventBus> bus;
  std::shared_ptr<agent::ToolRegistry> tools;
  std::shared_ptr<agent::SlashCommandRegistry> slash_commands;
  std::shared_ptr<exec::WorldRegistry> worlds;
  std::shared_ptr<agent::SessionManager> session_mgr;
  std::shared_ptr<compat::SessionStore> session_store;
  std::shared_ptr<compat::CredentialStore> cred_store;
  std::shared_ptr<compat::ConfigStore> config_store;
  std::shared_ptr<llm::ProviderRegistry> providers;
  std::shared_ptr<net::IHttpTransport> http;
  ThreadPool* thread_pool = nullptr;
  ThreadPool* connector_io_pool = nullptr;  // 由 PluginManager 自动填充的连接器独立 I/O 线程池
  std::stop_token connector_io_stop;        // 由 PluginManager 自动填充的全局连接器停机取消令牌
  std::function<bool(std::string_view url)> open_external_url;  // 桌面端注入系统浏览器打开回调（无头 CLI 留空）
  std::shared_ptr<ServiceRegistry> service_registry = std::make_shared<ServiceRegistry>();
  std::function<void(std::string_view plugin_id, std::string error_msg)> on_plugin_runtime_error;
  std::function<void(std::string_view plugin_id, PluginComponentInfo comp)> on_plugin_component_recorded;
  std::function<void(std::string_view key, std::function<void()>)> register_shutdown_hook;  // 由 PluginManager 注入的停机收尾注册入口
};

// 插件激活期间使用的受控门面：所有注册动作均自动挂载至 PluginScope
class PluginContext {
public:
  PluginContext(std::string plugin_id,
                nlohmann::json resolved_config,
                PluginHostServices& host,
                PluginScope& scope);

  const std::string& pluginId() const noexcept { return plugin_id_; }
  std::filesystem::path dataDir() const;
  const nlohmann::json& config() const noexcept { return config_; }
  std::stop_token stopToken() const noexcept { return scope_.stopToken(); }
  bool isComponentDisabled(std::string_view kind, std::string_view id) const;

  // 1) 注册 Agent 工具与斜杠指令
  void registerTool(std::shared_ptr<agent::ITool> tool);
  void registerSlashCommand(agent::SlashCommandSpec spec, agent::SlashCommandHandler handler);

  // 2) 注册 EventBus 广播监听与 Waterfall 拦截器
  template <typename EventT>
  void on(std::function<void(const EventT&)> handler) {
    if (host_.bus) {
      scope_.bind(host_.bus->subscribe<EventT>(std::move(handler)));
    }
  }

  template <typename ContextT>
  void intercept(std::function<void(ContextT&, const std::function<void()>&)> mw) {
    if (host_.bus) {
      scope_.bind(host_.bus->intercept<ContextT>(std::move(mw)));
    }
  }

  // 3) 注册内置随附技能或首轮上下文贡献器
  void registerBundledSkill(compat::SkillDescriptor skill);
  void registerBootstrapContributor(
      std::function<std::optional<agent::SessionBootstrapItem>(const agent::SessionRef&)> fn);

  // 4) 注册会话执行世界 scheme 提供者
  void registerWorldProvider(std::string scheme, exec::WorldProvider provider);

  // 5) 向指定活跃会话写入插件命名空间事件（按原版规范落盘为 "plugin:<pluginId>/<event_name>" 且 ignorable: true）
  Result<void> emitSessionPluginEvent(std::string_view session_id,
                                      std::string_view event_name,
                                      nlohmann::json data);

  // 6) 类型化服务导出与获取
  template <typename ServiceT>
  void provideService(std::shared_ptr<ServiceT> svc) {
    if (!host_.service_registry || !svc) return;
    host_.service_registry->put<ServiceT>(std::move(svc));
    auto reg = host_.service_registry;
    scope_.defer([reg]() { reg->remove<ServiceT>(); });
  }

  template <typename ServiceT>
  std::shared_ptr<ServiceT> service() const {
    return host_.service_registry ? host_.service_registry->get<ServiceT>() : nullptr;
  }

  // 7) 基础设施访问器（同时提供 shared_ptr 供异步工具安全持有）
  const std::filesystem::path& dshHome() const noexcept { return host_.dsh_home; }
  EventBus& eventBus() const noexcept { return *host_.bus; }
  std::shared_ptr<EventBus> eventBusPtr() const noexcept { return host_.bus; }
  agent::ToolRegistry& tools() const noexcept { return *host_.tools; }
  std::shared_ptr<agent::ToolRegistry> toolsPtr() const noexcept { return host_.tools; }
  agent::SlashCommandRegistry& slashCommands() const noexcept { return *host_.slash_commands; }
  exec::WorldRegistry& worldRegistry() const noexcept { return *host_.worlds; }
  std::shared_ptr<exec::WorldRegistry> worldRegistryPtr() const noexcept { return host_.worlds; }
  agent::SessionManager& sessionManager() const noexcept { return *host_.session_mgr; }
  std::shared_ptr<agent::SessionManager> sessionManagerPtr() const noexcept { return host_.session_mgr; }
  compat::SessionStore& sessionStore() const noexcept { return *host_.session_store; }
  std::shared_ptr<compat::SessionStore> sessionStorePtr() const noexcept { return host_.session_store; }
  compat::CredentialStore& credentialStore() const noexcept { return *host_.cred_store; }
  std::shared_ptr<compat::CredentialStore> credentialStorePtr() const noexcept { return host_.cred_store; }
  std::shared_ptr<compat::ConfigStore> configStore() const noexcept { return host_.config_store; }
  llm::ProviderRegistry& providers() const noexcept { return *host_.providers; }
  std::shared_ptr<llm::ProviderRegistry> providersPtr() const noexcept { return host_.providers; }
  net::IHttpTransport& http() const noexcept { return *host_.http; }
  std::shared_ptr<net::IHttpTransport> httpPtr() const noexcept { return host_.http; }
  std::shared_ptr<ServiceRegistry> serviceRegistryPtr() const noexcept { return host_.service_registry; }
  std::shared_ptr<agent::DynamicSkillRegistry> dynamicSkills() const noexcept;
  ThreadPool* threadPool() const noexcept { return host_.thread_pool; }
  ThreadPool* connectorIoPool() const noexcept { return host_.connector_io_pool; }
  std::stop_token connectorIoStop() const noexcept { return host_.connector_io_stop; }
  bool openExternalUrl(std::string_view url) const;
  std::function<bool(std::string_view url)> openExternalUrlFn() const { return host_.open_external_url; }
  void registerShutdownHook(std::function<void()> hook, std::string_view hook_key = {}) const;

  void defer(std::function<void()> cleanup) { scope_.defer(std::move(cleanup)); }
  void recordComponent(PluginComponentInfo comp) { scope_.recordComponent(std::move(comp)); }
  void reportRuntimeError(std::string err) const;
  std::function<void(std::string)> runtimeErrorReporter() const;
  std::function<void(PluginComponentInfo)> dynamicComponentRecorder() const;

private:
  std::string plugin_id_;
  nlohmann::json config_;
  PluginHostServices& host_;
  PluginScope& scope_;
};

}  // namespace dsh::plugin
