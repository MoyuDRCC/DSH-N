#pragma once

#include "compat/config_store.h"
#include "plugin/bundle_plugin.h"
#include "plugin/plugin_compatibility.h"
#include "plugin/plugin_context.h"

#include <atomic>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace dsh::plugin {

// 无头插件核心管理器：
// - 统一管理静态内置插件与 $DSH_HOME/plugins/*/plugin.json 外部目录包
// - 按 depends_on 执行 Kahn 拓扑激活，并在停用时执行反向依赖级联停用
// - 停用时严格先发送 PluginWillDisableEvent -> PluginScope::reset() -> 销毁 IPlugin 实例
class PluginManager {
public:
  using OfficialConnectorProgressCb =
      std::function<void(std::string_view stage, std::string_view detail)>;
  using OfficialConnectorInstallFn =
      std::function<Result<void>(std::string_view plugin_id,
                                 const OfficialConnectorProgressCb& progress_cb,
                                 std::stop_token stop)>;
  using OfficialConnectorUninstallFn = std::function<Result<void>(std::string_view plugin_id)>;

  explicit PluginManager(PluginHostServices host);
  ~PluginManager();

  PluginManager(const PluginManager&) = delete;
  PluginManager& operator=(const PluginManager&) = delete;

  // 注册静态内置插件（仅登记清单与工厂，不立即实例化）
  void registerBuiltin(PluginManifest manifest, PluginFactory factory);

  // 扫描外部插件目录（默认 $DSH_HOME/plugins）
  size_t discoverBundles(const std::filesystem::path& plugins_root = {});

  // 应用持久化配置并导出最新插件状态字典（供 ConfigStore 读写）
  void applySavedStates(const std::unordered_map<std::string, compat::PluginSavedState>& saved);
  std::unordered_map<std::string, compat::PluginSavedState> exportSavedStates() const;

  // 批量拓扑启动与幂等 4 步逆序全量关闭
  void startAll();
  void shutdownAll();

  // 允许核心运行时底座注册无阻塞停机收尾钩子（在插件逆序停用后、连接器 I/O 池关闭前执行）；
  // 指定非空 key 时按 key 幂等覆盖，防止插件热重启重复累积旧钩子
  void registerShutdownHook(std::function<void()> hook);
  void registerShutdownHook(std::string key, std::function<void()> hook);

  // 官方连接器原生安装/卸载委托与三态标记
  void setOfficialConnectorHandler(OfficialConnectorInstallFn install_fn,
                                   OfficialConnectorUninstallFn uninstall_fn);
  Result<void> installOfficialConnector(std::string_view id,
                                        OfficialConnectorProgressCb progress_cb = {},
                                        std::stop_token stop = {});
  Result<void> uninstallOfficialConnector(std::string_view id);
  Result<void> markOfficialConnectorInstalled(std::string_view id, bool installed);

  // 热切换插件启用状态（启用时自动拉起前置依赖；停用时自动级联停用下游依赖插件）
  Result<void> setPluginEnabled(std::string_view id, bool enabled);

  // 热更新插件配置（与 schema 默认值及边界合并后原地通知或轻量重启生效）
  Result<void> updatePluginConfig(std::string_view id, nlohmann::json config_patch);

  // 安装 / 预检 / 卸载外部目录包与 .dshn 安装包
  Result<PackagePreviewInfo> inspectPackageFile(const std::filesystem::path& pkg_path) const;
  Result<std::string> installPackageFile(const std::filesystem::path& pkg_path,
                                         bool enable_immediately = true);
  // 统一安全目录安装/覆盖更新入口（覆盖前先停用旧实例释放 Windows 映像与 WebView 句柄）
  Result<std::string> installBundleFromDirectory(const std::filesystem::path& src_dir,
                                                 bool enable_immediately = true);
  Result<std::string> installBundleSpec(const nlohmann::json& manifest_json,
                                        const std::unordered_map<std::string, std::string>& extra_files = {},
                                        bool enable_immediately = true);
  Result<void> uninstallBundle(std::string_view id, bool purge_data = false);
  Result<void> restartPlugin(std::string_view id);

  // 更新（目标版本必须严格高于已安装版本）与回滚（切回保留的 last-good 版本）
  // 两者都把被替换版本留作新的 last-good；失败时自动恢复原版本，用户配置与启用意图保持不变
  Result<PluginUpdateInfo> updateBundleFromPackage(const std::filesystem::path& pkg_path);
  Result<PluginUpdateInfo> updateBundleFromDirectory(const std::filesystem::path& src_dir);
  Result<PluginUpdateInfo> rollbackBundle(std::string_view id);

  // rc.4 profiles/desktop/compatibility.json：精确 id@version → 允许的精确宿主版本列表
  std::map<std::string, std::vector<std::string>> pluginVersionExemptions(std::vector<std::string>* warnings = nullptr) const;
  Result<void> setPluginVersionExemption(std::string_view package_version, std::string_view runtime_version,
                                         bool enabled, bool accept_risk);
  void reportPluginFailure(std::string_view id, std::string error_msg);

  std::vector<PluginRuntimeInfo> listPlugins() const;
  std::optional<PluginRuntimeInfo> getPluginInfo(std::string_view id) const;
  bool isActive(std::string_view id) const;
  bool isEnabledIntent(std::string_view id) const;

  ServiceRegistry& services() const noexcept { return *host_.service_registry; }
  PluginHostServices& hostServices() noexcept { return host_; }
  ThreadPool* connectorIoPool() const noexcept { return connector_io_pool_.get(); }
  std::stop_token connectorIoStop() const noexcept { return connector_io_stop_.get_token(); }

private:
  struct ManagedEntry {
    PluginManifest manifest;
    PluginFactory factory;
    std::filesystem::path bundle_dir;
    bool installed = true;
    bool has_installed_decision = false;
    bool enabled_intent = false;
    PluginState state = PluginState::Disabled;
    nlohmann::json user_config = nlohmann::json::object();
    nlohmann::json effective_config = nlohmann::json::object();
    std::string last_error;
    PluginHostRequirement host_requirement;  // 原始 plugin.json 声明的宿主版本要求
    PluginHostCompatibility host_compat;     // 最近一次预检结果（含精确版本豁免）
    std::string last_good_version;           // 非空表示 history/<id>/last-good 可回滚
    std::unique_ptr<PluginScope> scope;
    std::unique_ptr<IPlugin> instance;
  };

  static nlohmann::json resolveEffectiveConfig(const PluginManifest& manifest, const nlohmann::json& raw);
  void syncForgeWorktreeCompanionLocked();
  std::vector<std::string> computeTopologicalOrderLocked() const;
  Result<void> activateOneById(const std::string& id);
  void deactivateOneById(const std::string& id, PluginState target_state = PluginState::Disabled);

  // 宿主版本兼容性预检（实现于 plugin_manager_install.cpp）
  PluginHostCompatibility evaluateHostCompatibility(const std::string& id, const std::string& version,
                                                    const PluginHostRequirement& requirement) const;
  // 用已校验的 staged_src 替换已安装目录：旧版本留作 last-good，失败时自动恢复（实现于 plugin_manager_install.cpp）
  Result<void> replaceInstalledBundleLocked(const std::string& id, const std::filesystem::path& staged_src,
                                            bool enable_after);

  PluginHostServices host_;
  std::stop_source connector_io_stop_;
  std::unique_ptr<ThreadPool> connector_io_pool_;
  // 声明在 host_ 之后：成员逆序析构，保证在总线释放前先退订（同时析构函数显式 reset）
  Subscription subagent_lifecycle_sub_;
  std::shared_ptr<std::atomic<bool>> alive_ = std::make_shared<std::atomic<bool>>(true);
  std::recursive_mutex lifecycle_mu_;
  mutable std::recursive_mutex mu_;
  struct ShutdownHookEntry {
    std::string key;
    std::function<void()> fn;
  };

  std::vector<std::string> registration_order_;
  std::unordered_map<std::string, ManagedEntry> entries_;
  std::unordered_set<std::string> installing_official_ids_;
  std::vector<ShutdownHookEntry> shutdown_hooks_;
  OfficialConnectorInstallFn official_install_fn_;
  OfficialConnectorUninstallFn official_uninstall_fn_;
};

// 统一解析官方插件与官方连接器规格串（支持短名、@deepseek-ai/dsh-*、@deepseek-ai/dsh-*@<ver> 及历史别名）
// 若提供 mgr，则优先匹配已注册的非隐藏内置清单并校验目标存在性；否则直接基于官方静态映射表返回规范插件 ID
std::string resolveOfficialPluginSpec(std::string_view spec, const PluginManager* mgr = nullptr);

}  // namespace dsh::plugin
