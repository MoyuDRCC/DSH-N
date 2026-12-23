#include "plugin/plugin_manager.h"

#include "agent/subagent_events.h"
#include "compat/paths.h"
#include "llm/auxiliary_model.h"
#include "plugin/services/external_plugin_service.h"
#include "plugin/services/ui_contribution_store.h"

#include <algorithm>
#include <queue>
#include <thread>
#include <unordered_set>
#include <utility>

namespace dsh::plugin {

namespace {

// 绑定 PluginManager 生命周期的受控管理服务，供创造模式工具安全自省与热重载插件
class PluginAdminServiceImpl final : public PluginAdminService {
public:
  PluginAdminServiceImpl(PluginManager* mgr, std::shared_ptr<std::atomic<bool>> alive)
      : mgr_(mgr), alive_(std::move(alive)) {}

  std::filesystem::path dshHome() const override {
    if (!alive_->load(std::memory_order_acquire) || !mgr_) return {};
    return mgr_->hostServices().dsh_home;
  }
  std::vector<PluginRuntimeInfo> listPlugins() const override {
    if (!alive_->load(std::memory_order_acquire) || !mgr_) return {};
    return mgr_->listPlugins();
  }
  std::optional<PluginRuntimeInfo> getPluginInfo(std::string_view id) const override {
    if (!alive_->load(std::memory_order_acquire) || !mgr_) return std::nullopt;
    return mgr_->getPluginInfo(id);
  }
  Result<std::string> installBundleFromDirectory(const std::filesystem::path& src_dir,
                                                 bool enable_immediately) override {
    if (!alive_->load(std::memory_order_acquire) || !mgr_) {
      return Error::make(ErrorDomain::Internal, "PLUGIN_MANAGER_STOPPED", "PluginManager unavailable");
    }
    return mgr_->installBundleFromDirectory(src_dir, enable_immediately);
  }
  Result<void> setPluginEnabled(std::string_view id, bool enabled) override {
    if (!alive_->load(std::memory_order_acquire) || !mgr_) {
      return Error::make(ErrorDomain::Internal, "PLUGIN_MANAGER_STOPPED", "PluginManager unavailable");
    }
    return mgr_->setPluginEnabled(id, enabled);
  }
  Result<void> restartPlugin(std::string_view id) override {
    if (!alive_->load(std::memory_order_acquire) || !mgr_) {
      return Error::make(ErrorDomain::Internal, "PLUGIN_MANAGER_STOPPED", "PluginManager unavailable");
    }
    return mgr_->restartPlugin(id);
  }
  Result<void> uninstallBundle(std::string_view id, bool purge_data) override {
    if (!alive_->load(std::memory_order_acquire) || !mgr_) {
      return Error::make(ErrorDomain::Internal, "PLUGIN_MANAGER_STOPPED", "PluginManager unavailable");
    }
    return mgr_->uninstallBundle(id, purge_data);
  }

private:
  PluginManager* mgr_ = nullptr;
  std::shared_ptr<std::atomic<bool>> alive_;
};

}  // namespace

PluginManager::PluginManager(PluginHostServices host)
    : host_(std::move(host)),
      connector_io_pool_(std::make_unique<ThreadPool>(3)) {
  // 由 PluginManager 统一持有并暴露连接器独立 I/O 池与全局停机取消令牌
  host_.connector_io_pool = connector_io_pool_.get();
  host_.connector_io_stop = connector_io_stop_.get_token();
  if (host_.bus) {
    // subagent/start|end 是宿主事件；插件通过 dsh.on('host_event', topic, payload) 订阅，不写会话日志。
    // 弱引用捕获事件总线：订阅槽位由 EventBus 自身持有，强捕获 bus 会形成引用环导致总线与处理器永不释放
    subagent_lifecycle_sub_ = host_.bus->subscribe<agent::SubagentLifecycleNotice>(
        [weak_bus = std::weak_ptr<EventBus>(host_.bus)](const agent::SubagentLifecycleNotice& ev) {
          auto bus = weak_bus.lock();
          if (!bus) return;
          nlohmann::json payload = {
              {"runId", ev.run_id}, {"provider", ev.provider}, {"parentSessionId", ev.parent_session_id},
              {"id", ev.id}, {"local", ev.local},
          };
          if (!ev.start) {
            payload["stopReason"] = ev.stop_reason;
            payload["lastAssistantMessage"] = ev.last_assistant_message;
          }
          bus->publish(PluginHostEventNotice{ev.start ? "subagent/start" : "subagent/end", std::move(payload)});
        });
  }

  if (!host_.service_registry) {
    host_.service_registry = std::make_shared<ServiceRegistry>();
  }
  if (!host_.service_registry->get<ExternalPluginUiRegistry>()) {
    host_.service_registry->put<ExternalPluginUiRegistry>(std::make_shared<ExternalPluginUiRegistry>());
  }
  if (!host_.service_registry->get<UiContributionStore>()) {
    auto contrib = std::make_shared<UiContributionStore>();
    if (!host_.dsh_home.empty()) {
      contrib->configureCacheDir(compat::nativeDataDir(host_.dsh_home));
    }
    host_.service_registry->put<UiContributionStore>(std::move(contrib));
  }
  // 共享辅助模型选择器：四个内建消费者通过 ServiceRegistry 取用同一实例，按 ConfigStore 最新快照解析。
  if (!host_.service_registry->get<llm::AuxiliaryModelService>()) {
    host_.service_registry->put<llm::AuxiliaryModelService>(
        std::make_shared<llm::AuxiliaryModelService>(host_.config_store, host_.providers));
  }
  host_.service_registry->put<PluginAdminService>(std::make_shared<PluginAdminServiceImpl>(this, alive_));
  auto alive = alive_;
  host_.on_plugin_runtime_error = [this, alive](std::string_view pid, std::string err) {
    if (alive->load(std::memory_order_acquire)) reportPluginFailure(pid, std::move(err));
  };
  host_.on_plugin_component_recorded = [this, alive](std::string_view pid, PluginComponentInfo comp) {
    if (!alive->load(std::memory_order_acquire)) return;
    std::scoped_lock lk(mu_);
    if (auto it = entries_.find(std::string(pid)); it != entries_.end() && it->second.scope) {
      it->second.scope->recordComponent(std::move(comp));
    }
  };
  host_.register_shutdown_hook = [this, alive](std::string_view key, std::function<void()> hook) {
    if (alive->load(std::memory_order_acquire)) {
      registerShutdownHook(std::string(key), std::move(hook));
    }
  };
}

PluginManager::~PluginManager() {
  alive_->store(false, std::memory_order_release);
  // 必须先于 host_（及其事件总线）退订，避免总线析构持锁时销毁本订阅而重入死锁
  subagent_lifecycle_sub_.reset();
  shutdownAll();
}

nlohmann::json PluginManager::resolveEffectiveConfig(const PluginManifest& manifest, const nlohmann::json& raw) {
  nlohmann::json out = raw.is_object() ? raw : nlohmann::json::object();
  for (const auto& field : manifest.config_schema) {
    if (!out.contains(field.key) || out[field.key].is_null()) {
      if (!field.default_value.is_null()) {
        out[field.key] = field.default_value;
      }
      continue;
    }
    if (field.kind == ConfigFieldKind::Int && out[field.key].is_number_integer()) {
      int64_t v = out[field.key].get<int64_t>();
      if (field.max_int > field.min_int) {
        v = std::clamp(v, field.min_int, field.max_int);
      } else if (v < field.min_int) {
        v = field.min_int;
      }
      out[field.key] = v;
    }
  }
  return out;
}

void PluginManager::registerBuiltin(PluginManifest manifest, PluginFactory factory) {
  if (manifest.id.empty() || !factory) return;
  std::scoped_lock lk(mu_);
  const std::string id = manifest.id;
  const bool existed = entries_.contains(id);
  ManagedEntry& e = entries_[id];
  // 官方连接器默认处于未安装态，必须经显式安装或持久化状态恢复后才可激活
  e.installed = !manifest.official_connector;
  e.has_installed_decision = false;
  e.enabled_intent = e.installed ? manifest.default_enabled : false;
  e.manifest = std::move(manifest);
  e.manifest.source = PluginSource::Builtin;
  e.factory = std::move(factory);
  e.effective_config = resolveEffectiveConfig(e.manifest, e.user_config);
  if (!existed) {
    registration_order_.push_back(id);
  }
}

void PluginManager::syncForgeWorktreeCompanionLocked() {
  auto fit = entries_.find("forge");
  auto wit = entries_.find("worktree");
  if (fit == entries_.end() || wit == entries_.end()) return;
  auto& forge = fit->second;
  auto& wt = wit->second;

  if (forge.enabled_intent) {
    wt.enabled_intent = true;
  } else {
    bool other_dep = false;
    for (const auto& [cid, cand] : entries_) {
      if (cid == "forge" || cid == "worktree" || !cand.enabled_intent) continue;
      if (std::find(cand.manifest.depends_on.begin(), cand.manifest.depends_on.end(), "worktree") !=
          cand.manifest.depends_on.end()) {
        other_dep = true;
        break;
      }
    }
    if (!other_dep) wt.enabled_intent = false;
  }

  if (!wt.user_config.is_object()) wt.user_config = nlohmann::json::object();
  const bool retain = forge.effective_config.contains("retain_on_archive") &&
                              forge.effective_config["retain_on_archive"].is_boolean()
                          ? forge.effective_config["retain_on_archive"].get<bool>()
                          : false;
  wt.user_config["retain_on_archive"] = retain;

  nlohmann::json mirrored = nlohmann::json::array();
  if (wt.user_config.contains("__disabled_components") && wt.user_config["__disabled_components"].is_array()) {
    for (const auto& item : wt.user_config["__disabled_components"]) {
      if (item.is_string()) {
        const auto& s = item.get_ref<const std::string&>();
        if (s != "tool:enter_worktree" && s != "tool:exit_worktree") mirrored.push_back(s);
      }
    }
  }
  if (forge.user_config.is_object() && forge.user_config.contains("__disabled_components") &&
      forge.user_config["__disabled_components"].is_array()) {
    for (const auto& item : forge.user_config["__disabled_components"]) {
      if (item.is_string()) {
        const auto& s = item.get_ref<const std::string&>();
        if (s == "tool:enter_worktree" || s == "tool:exit_worktree") mirrored.push_back(s);
      }
    }
  }
  if (mirrored.empty()) wt.user_config.erase("__disabled_components");
  else wt.user_config["__disabled_components"] = std::move(mirrored);

  wt.effective_config = resolveEffectiveConfig(wt.manifest, wt.user_config);
}

void PluginManager::applySavedStates(const std::unordered_map<std::string, compat::PluginSavedState>& saved) {
  std::scoped_lock lk(mu_);
  for (auto& [id, entry] : entries_) {
    auto it = saved.find(id);
    if (it == saved.end()) continue;
    if (entry.manifest.official_connector && it->second.installed.has_value()) {
      entry.installed = *it->second.installed;
      entry.has_installed_decision = true;
    }
    if (it->second.enabled.has_value()) {
      entry.enabled_intent = *it->second.enabled;
    }
    if (!entry.installed) {
      entry.enabled_intent = false;
    }
    if (it->second.config.is_object()) {
      entry.user_config = it->second.config;
      entry.effective_config = resolveEffectiveConfig(entry.manifest, entry.user_config);
    }
  }
  syncForgeWorktreeCompanionLocked();
}

std::unordered_map<std::string, compat::PluginSavedState> PluginManager::exportSavedStates() const {
  std::scoped_lock lk(mu_);
  std::unordered_map<std::string, compat::PluginSavedState> out;
  for (const auto& [id, entry] : entries_) {
    compat::PluginSavedState st;
    if (entry.manifest.official_connector) {
      if (entry.has_installed_decision) {
        st.installed = entry.installed;
        st.enabled = entry.enabled_intent;
      }
    } else {
      st.enabled = entry.enabled_intent;
    }
    st.config = entry.user_config;
    out[id] = std::move(st);
  }
  return out;
}

std::vector<std::string> PluginManager::computeTopologicalOrderLocked() const {
  std::unordered_map<std::string, int> indegree;
  std::unordered_map<std::string, std::vector<std::string>> dependents;
  for (const auto& id : registration_order_) {
    indegree[id] = 0;
  }
  for (const auto& id : registration_order_) {
    const auto& entry = entries_.at(id);
    for (const auto& dep : entry.manifest.depends_on) {
      if (entries_.contains(dep)) {
        dependents[dep].push_back(id);
        ++indegree[id];
      }
    }
  }

  std::queue<std::string> q;
  for (const auto& id : registration_order_) {
    if (indegree[id] == 0) q.push(id);
  }

  std::vector<std::string> order;
  order.reserve(registration_order_.size());
  while (!q.empty()) {
    std::string cur = std::move(q.front());
    q.pop();
    order.push_back(cur);
    if (auto it = dependents.find(cur); it != dependents.end()) {
      for (const auto& nxt : it->second) {
        if (--indegree[nxt] == 0) {
          q.push(nxt);
        }
      }
    }
  }

  // 若存在环依赖，将其余项按注册顺序附于末尾并在激活时拦截报错
  if (order.size() < registration_order_.size()) {
    std::unordered_set<std::string> seen(order.begin(), order.end());
    for (const auto& id : registration_order_) {
      if (!seen.contains(id)) order.push_back(id);
    }
  }
  return order;
}

Result<void> PluginManager::activateOneById(const std::string& id) {
  PluginFactory factory;
  nlohmann::json eff_cfg;
  std::string dep_err;
  std::string preflight_code;
  std::string preflight_err;
  // 先读豁免文件再做锁内判定：避免在 mu_ 内做文件 I/O，也保证同一批判定使用同一份快照
  const auto exemptions = readVersionExemptions(host_.dsh_home).exemptions;
  {
    std::scoped_lock lk(mu_);
    auto it = entries_.find(id);
    if (it == entries_.end()) {
      return Error::make(ErrorDomain::Internal, "PLUGIN_NOT_FOUND", "Unknown plugin: " + id);
    }
    auto& entry = it->second;
    if (!entry.installed) {
      entry.state = PluginState::Disabled;
      entry.enabled_intent = false;
      entry.last_error = "Official connector is not installed: " + id;
      return Error::make(ErrorDomain::Internal, "PLUGIN_NOT_INSTALLED", entry.last_error);
    }
    if (entry.state == PluginState::Active) return Result<void>::success();
    for (const auto& dep : entry.manifest.depends_on) {
      auto dit = entries_.find(dep);
      if (dit == entries_.end() || dit->second.state != PluginState::Active) {
        entry.state = PluginState::BlockedByDependency;
        entry.last_error = "Missing or inactive dependency: " + dep;
        dep_err = entry.last_error;
        break;
      }
    }
    if (dep_err.empty()) {
      // 先做运行时类型与宿主版本 preflight：不通过则进入 Failed 并保留可读诊断
      const std::string runtime_diag = unsupportedRuntimeDiagnostic(entry.manifest.runtime.type);
      if (!runtime_diag.empty()) {
        preflight_code = "UNSUPPORTED_RUNTIME";
        preflight_err = runtime_diag;
      } else {
        entry.host_compat = evaluatePluginHostCompatibility(id, entry.manifest.version, entry.host_requirement, exemptions);
        if (!entry.host_compat.compatible) {
          preflight_code = "HOST_INCOMPATIBLE";
          preflight_err = entry.host_compat.warning;
        }
      }
      if (preflight_err.empty()) {
        entry.effective_config = resolveEffectiveConfig(entry.manifest, entry.user_config);
        eff_cfg = entry.effective_config;
        factory = entry.factory;
      } else {
        entry.state = PluginState::Failed;
        entry.last_error = preflight_err;
      }
    }
  }
  if (!dep_err.empty()) {
    if (host_.bus) host_.bus->publish(PluginStateChangedEvent{id, PluginState::BlockedByDependency});
    return Error::make(ErrorDomain::Internal, "PLUGIN_DEPENDENCY_INACTIVE", dep_err);
  }
  if (!preflight_err.empty()) {
    if (host_.bus) host_.bus->publish(PluginStateChangedEvent{id, PluginState::Failed});
    return Error::make(ErrorDomain::Internal, preflight_code, preflight_err);
  }

  auto scope = std::make_unique<PluginScope>();
  auto inst = factory ? factory() : nullptr;
  if (!inst) {
    {
      std::scoped_lock lk(mu_);
      if (auto it = entries_.find(id); it != entries_.end()) {
        it->second.state = PluginState::Failed;
        it->second.last_error = "Plugin factory returned null";
      }
    }
    return Error::make(ErrorDomain::Internal, "PLUGIN_FACTORY_NULL", "Plugin factory returned null");
  }

  // 在释放 mu_ 的状态下执行插件激活，避免激活内部或后台任务查询快照造成交叉死锁
  PluginContext ctx(id, eff_cfg, host_, *scope);
  auto res = inst->activate(ctx);
  if (!res) {
    scope->reset();
    inst.reset();
    {
      std::scoped_lock lk(mu_);
      if (auto it = entries_.find(id); it != entries_.end()) {
        it->second.state = PluginState::Failed;
        it->second.last_error = res.error().message;
      }
    }
    if (host_.bus) host_.bus->publish(PluginStateChangedEvent{id, PluginState::Failed});
    return res.error();
  }

  {
    std::scoped_lock lk(mu_);
    if (auto it = entries_.find(id); it != entries_.end()) {
      it->second.scope = std::move(scope);
      it->second.instance = std::move(inst);
      it->second.state = PluginState::Active;
      it->second.last_error.clear();
    }
  }
  if (host_.bus) {
    host_.bus->publish(PluginStateChangedEvent{id, PluginState::Active});
  }
  return Result<void>::success();
}

void PluginManager::deactivateOneById(const std::string& id, PluginState target_state) {
  std::unique_ptr<PluginScope> doomed_scope;
  std::unique_ptr<IPlugin> doomed_inst;
  bool was_live = false;
  PluginState prev_state = PluginState::Disabled;
  {
    std::scoped_lock lk(mu_);
    auto it = entries_.find(id);
    if (it == entries_.end()) return;
    auto& entry = it->second;
    prev_state = entry.state;
    was_live = (entry.state == PluginState::Active || entry.scope || entry.instance);
    doomed_scope = std::move(entry.scope);
    doomed_inst = std::move(entry.instance);
    entry.state = target_state;
    if (target_state == PluginState::Disabled) {
      entry.last_error.clear();
    }
  }

  // 在释放 mu_ 的状态下广播通知、等待后台任务排空并析构实例，彻底消除 AB-BA 锁反转
  if (was_live) {
    if (host_.bus) {
      host_.bus->publish(PluginWillDisableEvent{id});
    }
    if (auto contrib = host_.service_registry ? host_.service_registry->get<UiContributionStore>() : nullptr) {
      contrib->removePlugin(id);
    }
    if (doomed_scope) {
      doomed_scope->reset();
      doomed_scope.reset();
    }
    doomed_inst.reset();
  }
  if ((was_live || prev_state != target_state) && host_.bus) {
    host_.bus->publish(PluginStateChangedEvent{id, target_state});
  }
}

void PluginManager::startAll() {
  std::scoped_lock llk(lifecycle_mu_);
  std::vector<std::pair<std::string, bool>> plan;
  {
    std::scoped_lock lk(mu_);
    const auto order = computeTopologicalOrderLocked();
    plan.reserve(order.size());
    for (const auto& id : order) {
      auto& entry = entries_.at(id);
      if (!entry.installed || !entry.enabled_intent) {
        if (!entry.installed) entry.enabled_intent = false;
        entry.state = PluginState::Disabled;
        if (auto contrib = host_.service_registry ? host_.service_registry->get<UiContributionStore>() : nullptr) {
          contrib->clearColdCacheForPlugin(id);
        }
        plan.emplace_back(id, false);
      } else {
        plan.emplace_back(id, true);
      }
    }
  }
  for (const auto& [id, want_enable] : plan) {
    if (want_enable) (void)activateOneById(id);
  }
}

void PluginManager::registerShutdownHook(std::function<void()> hook) {
  registerShutdownHook({}, std::move(hook));
}

void PluginManager::registerShutdownHook(std::string key, std::function<void()> hook) {
  if (!hook) return;
  std::function<void()> old_fn;
  {
    std::scoped_lock lk(mu_);
    bool replaced = false;
    if (!key.empty()) {
      for (auto& entry : shutdown_hooks_) {
        if (entry.key == key) {
          old_fn = std::exchange(entry.fn, std::move(hook));
          replaced = true;
          break;
        }
      }
    }
    if (!replaced) {
      shutdown_hooks_.push_back({std::move(key), std::move(hook)});
    }
  }
  // 离开 mu_ 后再析构 old_fn，防止热重启覆盖钩子时在锁内触发旧服务析构与阻塞停机
}

void PluginManager::shutdownAll() {
  std::scoped_lock llk(lifecycle_mu_);
  // 步骤 1：广播连接器全局取消信号，中断在途下载/CLI/探活/OAuth/重连任务
  connector_io_stop_.request_stop();

  // 步骤 2：按拓扑逆序停用全部插件（O(1) 摘除工具、账号、技能与观察者）
  std::vector<std::string> order;
  {
    std::scoped_lock lk(mu_);
    order = computeTopologicalOrderLocked();
  }
  for (auto it = order.rbegin(); it != order.rend(); ++it) {
    deactivateOneById(*it, PluginState::Disabled);
  }

  // 步骤 3：并发执行核心底座注册的停机收尾钩子（总上限由各钩子严格控制在 <=3s，绝不向已关闭池投递）；
  // 在当前栈帧保留 hooks 直至步骤 4 线程池完全 join 之后再释放，避免服务提前析构引发 UAF 或二次等待
  std::vector<ShutdownHookEntry> hooks;
  {
    std::scoped_lock lk(mu_);
    hooks.swap(shutdown_hooks_);
  }
  if (hooks.size() == 1) {
    if (hooks[0].fn) {
      try {
        hooks[0].fn();
      } catch (...) {
      }
    }
  } else if (hooks.size() > 1) {
    std::vector<std::thread> waiters;
    waiters.reserve(hooks.size());
    for (const auto& entry : hooks) {
      if (!entry.fn) continue;
      waiters.emplace_back([fn = &entry.fn]() noexcept {
        try {
          (*fn)();
        } catch (...) {
        }
      });
    }
    for (auto& t : waiters) {
      if (t.joinable()) t.join();
    }
  }

  // 步骤 4：排空并安全 join 连接器独立 I/O 线程池（幂等）；返回后释放 hooks 析构底层服务
  if (connector_io_pool_) {
    connector_io_pool_->shutdown();
  }
}

Result<void> PluginManager::setPluginEnabled(std::string_view id, bool enabled) {
  std::scoped_lock llk(lifecycle_mu_);
  const std::string target_id(id);
  if (enabled) {
    std::vector<std::pair<std::string, bool>> to_activate;
    {
      std::scoped_lock lk(mu_);
      auto it = entries_.find(target_id);
      if (it == entries_.end()) {
        return Error::make(ErrorDomain::Internal, "PLUGIN_NOT_FOUND", "Unknown plugin: " + target_id);
      }
      std::unordered_set<std::string> to_enable;
      std::queue<std::string> q;
      q.push(it->first);
      to_enable.insert(it->first);
      while (!q.empty()) {
        const std::string cur = std::move(q.front());
        q.pop();
        auto cit = entries_.find(cur);
        if (cit == entries_.end()) {
          return Error::make(ErrorDomain::Internal, "MISSING_DEPENDENCY", "Required dependency missing: " + cur);
        }
        if (!cit->second.installed) {
          return Error::make(ErrorDomain::Internal, "PLUGIN_NOT_INSTALLED",
                             "Official connector is not installed: " + cur);
        }
        for (const auto& dep : cit->second.manifest.depends_on) {
          if (!entries_.contains(dep)) {
            return Error::make(ErrorDomain::Internal, "MISSING_DEPENDENCY", "Required dependency missing: " + dep);
          }
          if (to_enable.insert(dep).second) q.push(dep);
        }
      }
      const auto order = computeTopologicalOrderLocked();
      for (const auto& pid : order) {
        if (to_enable.contains(pid)) {
          to_activate.emplace_back(pid, entries_.at(pid).enabled_intent);
        }
      }
    }

    for (const auto& [pid, prev_intent] : to_activate) {
      auto r = activateOneById(pid);
      std::scoped_lock lk(mu_);
      auto& e = entries_.at(pid);
      if (!r) {
        e.enabled_intent = prev_intent;
        if (pid == target_id) return r;
        auto& req = entries_.at(target_id);
        req.enabled_intent = false;
        req.state = PluginState::BlockedByDependency;
        req.last_error = r.error().message;
        return r;
      }
      e.enabled_intent = true;
    }
    return Result<void>::success();
  }

  std::vector<std::pair<std::string, PluginState>> disable_plan;
  {
    std::scoped_lock lk(mu_);
    auto it = entries_.find(target_id);
    if (it == entries_.end()) {
      return Error::make(ErrorDomain::Internal, "PLUGIN_NOT_FOUND", "Unknown plugin: " + target_id);
    }
    std::unordered_set<std::string> to_disable;
    std::queue<std::string> q;
    q.push(it->first);
    to_disable.insert(it->first);
    while (!q.empty()) {
      const std::string cur = std::move(q.front());
      q.pop();
      for (const auto& [cand_id, cand] : entries_) {
        const bool depends = std::find(cand.manifest.depends_on.begin(),
                                       cand.manifest.depends_on.end(),
                                       cur) != cand.manifest.depends_on.end();
        if (depends && to_disable.insert(cand_id).second) q.push(cand_id);
      }
    }
    // forge 与内部隐藏模块 worktree 成对联动：停用 forge 且无其他启用插件依赖 worktree 时一并停用 worktree
    if (to_disable.contains("forge") && entries_.contains("worktree")) {
      bool other_dep = false;
      for (const auto& [cid, cand] : entries_) {
        if (to_disable.contains(cid) || !cand.enabled_intent) continue;
        if (std::find(cand.manifest.depends_on.begin(), cand.manifest.depends_on.end(), "worktree") !=
            cand.manifest.depends_on.end()) {
          other_dep = true;
          break;
        }
      }
      if (!other_dep) to_disable.insert("worktree");
    }

    const auto order = computeTopologicalOrderLocked();
    for (auto rit = order.rbegin(); rit != order.rend(); ++rit) {
      if (!to_disable.contains(*rit)) continue;
      auto& e = entries_.at(*rit);
      if (*rit == target_id || (*rit == "worktree" && target_id == "forge")) {
        e.enabled_intent = false;
        disable_plan.emplace_back(*rit, PluginState::Disabled);
      } else if (e.enabled_intent) {
        e.last_error = "Dependency disabled: " + target_id;
        disable_plan.emplace_back(*rit, PluginState::BlockedByDependency);
      }
    }
  }

  for (const auto& [pid, st] : disable_plan) {
    deactivateOneById(pid, st);
  }
  return Result<void>::success();
}

Result<void> PluginManager::updatePluginConfig(std::string_view id, nlohmann::json config_patch) {
  std::scoped_lock llk(lifecycle_mu_);
  const std::string target_id(id);

  auto disabledSet = [](const nlohmann::json& cfg, bool only_worktree_tools) {
    std::unordered_set<std::string> out;
    if (!cfg.is_object() || !cfg.contains("__disabled_components") ||
        !cfg["__disabled_components"].is_array()) {
      return out;
    }
    for (const auto& item : cfg["__disabled_components"]) {
      if (!item.is_string()) continue;
      const auto& s = item.get_ref<const std::string&>();
      if (!only_worktree_tools || s == "tool:enter_worktree" || s == "tool:exit_worktree") {
        out.insert(s);
      }
    }
    return out;
  };

  IPlugin* target_inst = nullptr;
  nlohmann::json target_eff_cfg;
  bool target_was_active = false;
  bool target_comp_changed = false;

  IPlugin* wt_inst = nullptr;
  nlohmann::json wt_eff_cfg;
  bool wt_was_active = false;
  bool wt_comp_changed = false;

  {
    std::scoped_lock lk(mu_);
    auto it = entries_.find(target_id);
    if (it == entries_.end()) {
      return Error::make(ErrorDomain::Internal, "PLUGIN_NOT_FOUND", "Unknown plugin: " + target_id);
    }
    auto& e = it->second;
    if (!e.user_config.is_object()) e.user_config = nlohmann::json::object();
    const auto prev_disabled = disabledSet(e.user_config, false);
    if (config_patch.is_object()) {
      for (auto pit = config_patch.begin(); pit != config_patch.end(); ++pit) {
        if (pit.value().is_null()) {
          e.user_config.erase(pit.key());
        } else {
          e.user_config[pit.key()] = pit.value();
        }
      }
    }
    target_comp_changed = (prev_disabled != disabledSet(e.user_config, false));
    e.effective_config = resolveEffectiveConfig(e.manifest, e.user_config);
    target_eff_cfg = e.effective_config;
    target_was_active = (e.state == PluginState::Active && e.instance != nullptr);
    target_inst = target_was_active ? e.instance.get() : nullptr;

    if (target_id == "forge") {
      if (auto wit = entries_.find("worktree"); wit != entries_.end()) {
        auto& wt = wit->second;
        if (!wt.user_config.is_object()) wt.user_config = nlohmann::json::object();
        const auto prev_wt_disabled = disabledSet(wt.user_config, true);
        const bool keep_wt_intent = (wt.state == PluginState::Active && wt.enabled_intent);
        syncForgeWorktreeCompanionLocked();
        if (keep_wt_intent) wt.enabled_intent = true;
        wt_comp_changed = (prev_wt_disabled != disabledSet(wt.user_config, true));
        wt_eff_cfg = wt.effective_config;
        wt_was_active = (wt.state == PluginState::Active && wt.instance != nullptr);
        wt_inst = wt_was_active ? wt.instance.get() : nullptr;
      }
    }
  }

  // 在释放 mu_ 的状态下调用 onConfigChanged，防止插件内触发 ui_notify_() 导致锁重入/反转
  bool wt_need_restart = false;
  if (wt_was_active && wt_inst) {
    if (wt_comp_changed || !wt_inst->onConfigChanged(wt_eff_cfg)) {
      wt_need_restart = true;
    }
  }

  bool target_need_restart = false;
  if (target_was_active && target_inst) {
    if (target_comp_changed || !target_inst->onConfigChanged(target_eff_cfg)) {
      target_need_restart = true;
    }
  }

  if (wt_need_restart) {
    if (target_was_active) {
      deactivateOneById("forge", PluginState::Disabled);
    }
    deactivateOneById("worktree", PluginState::Disabled);
    auto wt_res = activateOneById("worktree");
    if (!wt_res) {
      if (target_was_active) {
        std::scoped_lock lk(mu_);
        if (auto fit = entries_.find("forge"); fit != entries_.end()) {
          fit->second.state = PluginState::BlockedByDependency;
          fit->second.last_error = wt_res.error().message;
        }
      }
      return wt_res;
    }
    if (target_was_active) {
      return activateOneById("forge");
    }
    return Result<void>::success();
  }

  if (target_need_restart) {
    deactivateOneById(target_id, PluginState::Disabled);
    return activateOneById(target_id);
  }
  return Result<void>::success();
}

Result<void> PluginManager::restartPlugin(std::string_view id) {
  std::scoped_lock llk(lifecycle_mu_);
  const std::string target_id(id);
  deactivateOneById(target_id, PluginState::Disabled);
  return setPluginEnabled(target_id, true);
}

void PluginManager::reportPluginFailure(std::string_view id, std::string error_msg) {
  const std::string target_id(id);
  {
    std::scoped_lock lk(mu_);
    auto it = entries_.find(target_id);
    if (it == entries_.end() || it->second.state == PluginState::Disabled) return;
    it->second.state = PluginState::Failed;
    it->second.last_error = std::move(error_msg);
  }
  if (auto contrib = host_.service_registry ? host_.service_registry->get<UiContributionStore>() : nullptr) {
    contrib->removePlugin(target_id);
  }
  if (host_.bus) {
    host_.bus->publish(PluginStateChangedEvent{target_id, PluginState::Failed});
  }
}

namespace {

std::vector<PluginComponentInfo> buildRuntimeComponents(const PluginManifest& manifest,
                                                        const PluginScope* scope,
                                                        const nlohmann::json& user_config) {
  std::unordered_set<std::string> disabled;
  if (user_config.is_object() && user_config.contains("__disabled_components") &&
      user_config["__disabled_components"].is_array()) {
    for (const auto& x : user_config["__disabled_components"]) {
      if (x.is_string()) disabled.insert(x.get<std::string>());
    }
  }

  auto finalizeComp = [&](PluginComponentInfo c) {
    if (c.kind == "service" || c.kind == "world") c.toggleable = false;
    if (c.toggleable && disabled.contains(c.kind + ":" + c.id)) c.enabled = false;
    return c;
  };

  const auto live_comps = scope ? scope->components() : std::vector<PluginComponentInfo>{};
  if (!live_comps.empty()) {
    std::vector<PluginComponentInfo> out;
    out.reserve(live_comps.size() + manifest.declared_components.size());
    std::unordered_set<std::string> seen;
    std::unordered_map<std::string, const PluginComponentInfo*> decl_map;
    for (const auto& dc : manifest.declared_components) {
      decl_map[dc.kind + ":" + dc.id] = &dc;
    }
    for (auto c : live_comps) {
      const std::string key = c.kind + ":" + c.id;
      seen.insert(key);
      if (auto dit = decl_map.find(key); dit != decl_map.end()) {
        if (c.detail_zh.empty() && !dit->second->detail_zh.empty()) c.detail_zh = dit->second->detail_zh;
        c.toggleable = dit->second->toggleable && c.toggleable;
      }
      out.push_back(finalizeComp(std::move(c)));
    }
    for (const auto& dc : manifest.declared_components) {
      if (!seen.contains(dc.kind + ":" + dc.id)) {
        out.push_back(finalizeComp(dc));
      }
    }
    return out;
  }

  std::vector<PluginComponentInfo> out;
  out.reserve(manifest.declared_components.size());
  for (const auto& dc : manifest.declared_components) {
    out.push_back(finalizeComp(dc));
  }
  return out;
}

}  // namespace

std::vector<PluginRuntimeInfo> PluginManager::listPlugins() const {
  std::scoped_lock lk(mu_);
  std::vector<PluginRuntimeInfo> out;
  out.reserve(registration_order_.size());
  for (const auto& id : registration_order_) {
    const auto& e = entries_.at(id);
    out.push_back(PluginRuntimeInfo{
        e.manifest,
        e.state,
        e.enabled_intent,
        e.effective_config,
        e.user_config,
        e.last_error,
        e.bundle_dir,
        buildRuntimeComponents(e.manifest, e.scope.get(), e.user_config),
        e.installed,
        e.host_compat,
        e.last_good_version,
        unsupportedRuntimeDiagnostic(e.manifest.runtime.type),
    });
  }
  return out;
}

std::optional<PluginRuntimeInfo> PluginManager::getPluginInfo(std::string_view id) const {
  std::scoped_lock lk(mu_);
  auto it = entries_.find(std::string(id));
  if (it == entries_.end()) return std::nullopt;
  const auto& e = it->second;
  return PluginRuntimeInfo{
      e.manifest,
      e.state,
      e.enabled_intent,
      e.effective_config,
      e.user_config,
      e.last_error,
      e.bundle_dir,
      buildRuntimeComponents(e.manifest, e.scope.get(), e.user_config),
      e.installed,
      e.host_compat,
      e.last_good_version,
      unsupportedRuntimeDiagnostic(e.manifest.runtime.type),
  };
}

bool PluginManager::isActive(std::string_view id) const {
  std::scoped_lock lk(mu_);
  auto it = entries_.find(std::string(id));
  return it != entries_.end() && it->second.state == PluginState::Active;
}

bool PluginManager::isEnabledIntent(std::string_view id) const {
  std::scoped_lock lk(mu_);
  auto it = entries_.find(std::string(id));
  return it != entries_.end() && it->second.enabled_intent;
}

std::map<std::string, std::vector<std::string>> PluginManager::pluginVersionExemptions(
    std::vector<std::string>* warnings) const {
  VersionExemptionFile file = readVersionExemptions(host_.dsh_home);
  if (warnings) *warnings = std::move(file.warnings);
  return file.exemptions;
}

Result<void> PluginManager::setPluginVersionExemption(std::string_view package_version,
                                                       std::string_view runtime_version, bool enabled,
                                                       bool accept_risk) {
  auto written = writeVersionExemption(host_.dsh_home, package_version, runtime_version, enabled, accept_risk);
  if (!written) return written;
  // 豁免变化后刷新当前宿主判定；不重载已运行插件（重试安装或重启后生效）
  const auto exemptions = readVersionExemptions(host_.dsh_home).exemptions;
  std::scoped_lock lk(mu_);
  for (auto& [id, entry] : entries_) {
    if (entry.manifest.source != PluginSource::Bundle) continue;
    entry.host_compat = evaluatePluginHostCompatibility(id, entry.manifest.version, entry.host_requirement, exemptions);
  }
  return Result<void>::success();
}

}  // namespace dsh::plugin
