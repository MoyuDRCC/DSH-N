#pragma once

#include "base/result.h"
#include "compat/config_store.h"
#include "compat/mcp_server_validation.h"
#include "plugin/builtins/connectors_service.h"
#include "plugin/plugin_manager.h"
#include "plugin/services/connector_account_service.h"
#include "plugin/services/mcp_manager_service.h"
#include "proto/mcp_config_importer.h"
#include "proto/mcp_probe.h"

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace dsh::ui {

class AppController;

// 官方连接器四阶段即时安装向导阶段（对齐原版 InstallState 生命周期）
enum class ConnectorInstallStage : uint8_t {
  Idle = 0,
  Confirmed = 1,
  Starting = 2,
  Running = 3,
  Applying = 4,
  Cancelling = 5,
  Done = 6,
  Failed = 7,
};

// 自定义 MCP 服务器隔离探活 UI 状态
struct CustomMcpProbeUiState {
  enum class Status : uint8_t {
    Idle = 0,
    Running = 1,
    Passed = 2,
    Failed = 3,
  };

  Status status = Status::Idle;
  size_t tool_count = 0;
  bool truncated = false;
  std::string message;
};

// 自定义 MCP 最近一次写操作失败提示（conflict 触发快照自动刷新）
struct CustomMcpFailureState {
  bool is_conflict = false;
  std::string message;
};

// 账号危险操作（退出登录/更换应用/重新绑定）二次确认弹窗状态
struct PendingAccountConfirm {
  std::string account_key;
  std::string op_kind;
  plugin::ConnectorAccountConfirm confirm;
};

// 独立连接器、自定义 MCP、导入与账号 UI 控制器：
// - 与 AccountController 同构，由 AppController 以 shared_ptr 持有并采用 weak_ptr + atomic<bool> alive_ 防悬空；
// - 全部耗时操作（下载安装、启停卸载、自定义 MCP 读写与探活、导入扫描、账号操作、卡片安装）均投递至
//   PluginManager::connectorIoPool() 异步执行，绝不阻塞 UI 主线程；
// - shutdown() 在 AppController::shutdown() 最开头执行：解绑全部服务回调并安全收敛在途向导与推荐卡片任务。
class ConnectorsController final : public std::enable_shared_from_this<ConnectorsController> {
public:
  using PersistPluginStatesFn = std::function<void()>;

  explicit ConnectorsController(std::weak_ptr<AppController> app);
  ~ConnectorsController() { shutdown(); }

  ConnectorsController(const ConnectorsController&) = delete;
  ConnectorsController& operator=(const ConnectorsController&) = delete;

  // 注入插件状态落盘回调（同步 AppController::config_.plugins 并异步写盘）
  void setPersistPluginStatesCallback(PersistPluginStatesFn fn);

  // 绑定底层连接器三大服务的 UI 通知、Toast 与语言回调
  void bindServices();
  void syncLanguage(bool english);

  // 幂等停机：置 alive_=false、解绑全部服务回调、取消安装向导与探活、将未决推荐卡片落盘 unconfirmed
  void shutdown();

  // 轻量检测双层 cordis.patch.yml 外部变更（比较 mtime + size；变化时重载并驱动 McpManagerService 对账）
  void checkExternalPatchReload();

  // ---- 官方连接器安装向导（四阶段即时安装） ----
  bool isInstallWizardOpen() const noexcept { return install_wizard_open_; }
  const std::string& installTargetId() const noexcept { return install_target_id_; }
  ConnectorInstallStage installStage() const noexcept { return install_stage_; }
  const std::vector<std::string>& installDetailLines() const noexcept { return install_detail_lines_; }
  const std::string& installError() const noexcept { return install_error_; }
  bool installWasCancelled() const noexcept { return install_was_cancelled_; }
  bool isInstallDetailsOpen() const noexcept { return install_details_open_; }
  void setInstallDetailsOpen(bool open);
  bool isInstallEnabling() const noexcept { return install_enabling_; }
  bool isInstallPending() const noexcept;
  bool isOfficialConnectorBusy(std::string_view connector_id) const;

  void startOfficialConnectorInstall(std::string connector_id);
  void retryOfficialConnectorInstall();
  void cancelOfficialConnectorInstall();
  void enableAfterInstall(std::string connector_id = {});
  void reopenInstallWizard();
  void closeInstallWizard();

  // ---- 激活引导弹窗与插件页离开清理 ----
  const std::string& activationTargetPluginId() const noexcept { return activation_target_plugin_id_; }
  bool isActivationModalVisible() const;
  void triggerActivationPrompt(std::string plugin_id);
  void clearActivationPrompt();
  void onLeavePluginsPage();

  // ---- 官方连接器异步启停与卸载 ----
  void setOfficialConnectorEnabledAsync(std::string connector_id,
                                        bool enabled,
                                        bool trigger_activation,
                                        std::function<void(bool ok)> on_done = {});
  void uninstallOfficialConnectorAsync(std::string connector_id,
                                       std::function<void(bool ok)> on_done = {});
  const std::string& lastConnectorSwitchFailedId() const noexcept { return last_switch_failed_id_; }
  void clearConnectorSwitchFailed();

  // ---- 自定义 MCP 异步事务、快照与隔离探活 ----
  plugin::ConnectorsSnapshot cachedSnapshot() const;
  std::vector<plugin::McpServerRuntimeSnapshot> listMcpRuntimeSnapshots() const;
  std::optional<plugin::McpServerRuntimeSnapshot> findMcpRuntimeSnapshot(std::string_view name) const;
  const CustomMcpProbeUiState* findProbeState(std::string_view server_name) const;
  bool isCustomServerSaving() const noexcept { return custom_saving_; }
  bool isCustomServerBusy(std::string_view row_id) const;
  const std::optional<CustomMcpFailureState>& customServerFailure() const noexcept { return custom_failure_; }
  void dismissCustomServerFailure();

  void refreshCustomServersAsync();
  void saveCustomServerAsync(compat::McpServerDraft draft,
                             std::string expected_revision,
                             std::optional<std::string> existing_row_id,
                             std::function<void(Result<plugin::ConnectorsSnapshot>)> on_done = {});
  void removeCustomServerAsync(std::string row_id,
                               std::string expected_revision,
                               std::function<void(Result<plugin::ConnectorsSnapshot>)> on_done = {});
  void setCustomServerEnabledAsync(std::string row_id,
                                   bool enabled,
                                   std::string expected_revision,
                                   std::function<void(Result<plugin::ConnectorsSnapshot>)> on_done = {});
  void probeCustomServerAsync(std::string row_id,
                              std::string server_name,
                              std::function<void(Result<proto::McpProbeResult>)> on_done = {});
  void scanImportsAsync(std::function<void(Result<proto::McpImportAllScan>)> on_done);
  void importServersAsync(std::vector<plugin::McpImportPick> picks,
                          std::function<void(Result<std::vector<plugin::McpImportItemOutcome>>)> on_done);

  // ---- 连接器账号查询、操作与危险操作二次确认 ----
  std::optional<plugin::ConnectorAccountEntry> findAccountForPlugin(std::string_view plugin_id_or_pkg) const;
  std::optional<plugin::ConnectorAccountEntry> findAccountByKey(std::string_view key) const;
  bool isAccountCommandBusy(std::string_view key) const;
  void startAccountOp(std::string key, std::string op_kind);
  void cancelAccountOp(std::string key, std::string op_id);
  void openAccountAuthUrl(std::string_view url);
  void refreshAllIdleAccounts();

  const std::optional<PendingAccountConfirm>& pendingAccountConfirm() const noexcept {
    return pending_account_confirm_;
  }
  void openAccountConfirm(std::string key, std::string op_kind, plugin::ConnectorAccountConfirm confirm);
  void confirmAccountOp();
  void cancelAccountConfirm();

  // ---- 对话内推荐卡片异步安装并启用 ----
  void installAndEnableFromActionCard(std::string session_id,
                                      std::filesystem::path log_path,
                                      std::string card_id,
                                      std::string plugin_id,
                                      std::string card_title = {});

private:
  struct FileStamp {
    int64_t mtime_ms = 0;
    uint64_t file_size = 0;
    bool exists = false;
    bool operator==(const FileStamp&) const noexcept = default;
  };

  struct InFlightCardRecord {
    std::string session_id;
    std::filesystem::path log_path;
    std::string card_id;
    std::string action;
    std::string title;
    std::shared_ptr<std::stop_source> stop;
    bool settled = false;
  };

  static FileStamp readFileStamp(const std::filesystem::path& path);
  static bool persistUnconfirmedCardDecisionSync(const std::shared_ptr<compat::SessionStore>& store,
                                                 const InFlightCardRecord& rec);

  void notifyUi() const;
  void postUiSafe(std::function<void(const std::shared_ptr<ConnectorsController>&,
                                     const std::shared_ptr<AppController>&)> fn);
  void persistPluginStatesUi(const std::shared_ptr<AppController>& ctrl) const;
  void postConnectorIo(std::function<void()> task) const;
  template <typename IoFn, typename UiFn>
  void postIoThenUi(IoFn io_work, UiFn on_ui);
  bool tryBeginOfficialConnectorOp(std::string& id_io, plugin::PluginManager*& out_pm);
  void runCustomServerMutationAsync(
      std::string busy_row_id,
      bool mark_saving,
      std::function<Result<plugin::ConnectorsSnapshot>(const std::shared_ptr<plugin::ConnectorsService>&)> work,
      std::function<void(Result<plugin::ConnectorsSnapshot>)> on_done);
  void runAccountOpAsync(
      std::string key,
      std::function<void(const std::shared_ptr<plugin::ConnectorAccountService>&)> work);

  void resetInstallWizardState() noexcept;
  template <typename Svc>
  std::shared_ptr<Svc> service() const;
  template <typename WorkFn, typename CbFn>
  void runConnectorsCallAsync(WorkFn work, CbFn on_done);

  std::weak_ptr<AppController> app_;
  std::atomic<bool> alive_{true};
  PersistPluginStatesFn persist_plugin_states_fn_;

  // 官方连接器安装向导状态（仅 UI 线程读写）
  bool install_wizard_open_ = false;
  std::string install_target_id_;
  ConnectorInstallStage install_stage_ = ConnectorInstallStage::Idle;
  std::vector<std::string> install_detail_lines_;
  std::string install_error_;
  bool install_was_cancelled_ = false;
  bool install_details_open_ = false;
  bool install_enabling_ = false;
  uint64_t install_gen_ = 0;
  std::stop_source install_stop_source_;

  // 激活引导与账号确认状态（仅 UI 线程读写）
  std::string activation_target_plugin_id_;
  std::optional<PendingAccountConfirm> pending_account_confirm_;
  std::unordered_set<std::string> busy_connectors_;
  std::string last_switch_failed_id_;
  std::unordered_set<std::string> busy_account_keys_;

  // 自定义 MCP 写操作与探活状态（仅 UI 线程读写）
  bool custom_saving_ = false;
  std::unordered_set<std::string> busy_custom_rows_;
  std::optional<CustomMcpFailureState> custom_failure_;
  std::unordered_map<std::string, CustomMcpProbeUiState> probes_;
  std::unordered_map<std::string, std::stop_source> probe_stops_;
  std::unordered_map<std::string, uint64_t> probe_gens_;

  // 双层 cordis.patch.yml 轻量外部变更签名追踪
  std::atomic<bool> patch_reload_in_flight_{false};
  mutable std::mutex patch_stamp_mu_;
  bool patch_stamps_initialized_ = false;
  FileStamp last_home_patch_stamp_;
  FileStamp last_desktop_patch_stamp_;

  // 在途对话推荐卡片任务注册表（供 shutdown() 立即中止并落盘 unconfirmed）
  mutable std::mutex in_flight_cards_mu_;
  std::unordered_map<std::string, std::shared_ptr<InFlightCardRecord>> in_flight_cards_;
};

}  // namespace dsh::ui
