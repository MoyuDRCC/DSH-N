#pragma once

#include "base/result.h"
#include "compat/config_store.h"
#include "compat/credentials.h"
#include "compat/mcp_server_validation.h"
#include "plugin/plugin_manager.h"
#include "plugin/services/mcp_manager_service.h"
#include "proto/mcp_config_importer.h"
#include "proto/mcp_probe.h"

#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <vector>

namespace dsh::plugin {

// 自定义 MCP 服务器列表与乐观锁版本号快照
struct ConnectorsSnapshot {
  std::vector<compat::McpServerConfig> rows;
  std::string revision;
};

// 导入提交的单条勾选项（附带预览期签发的防 TOCTOU HMAC 摘要）
struct McpImportPick {
  std::string id;
  std::string hmac_digest;
};

enum class McpImportItemOutcomeStatus : uint8_t {
  Imported = 0,
  Skipped = 1,
  Failed = 2,
};

struct McpImportItemOutcome {
  std::string id;
  McpImportItemOutcomeStatus status = McpImportItemOutcomeStatus::Skipped;
  std::string message;
};

// 自定义 MCP 事务与外部导入服务（由隐藏常驻底座 connector-runtime 提供，不依赖 connectors Tab 开关）：
// - 所有变更经 serial_mu_ 串行化，结合 ConfigStore::mutateMcpPatch 执行两级 revision 乐观锁；
// - 完整执行 11 条草稿校验、防越权/防跨行凭据引用检查、写失败回滚不落新密钥与 dropGrant 保护；
// - 持有 32 字节随机实例密钥用于 Codex / Claude Code 导入防 TOCTOU 验签。
class ConnectorsService {
public:
  ConnectorsService(std::shared_ptr<compat::ConfigStore> config_store,
                    std::shared_ptr<compat::CredentialStore> creds,
                    std::shared_ptr<McpManagerService> mcp_mgr,
                    std::vector<compat::McpServerConfig> initial_rows = {});
  ~ConnectorsService();

  ConnectorsService(const ConnectorsService&) = delete;
  ConnectorsService& operator=(const ConnectorsService&) = delete;

  // 从磁盘加载最新 MCP 行与 revision 并同步内存缓存
  Result<ConnectorsSnapshot> snapshot();
  // 零磁盘 I/O 读取最近一次内存缓存快照（供高频 UI 渲染使用）
  ConnectorsSnapshot cachedSnapshot() const;

  // 新建或编辑自定义 MCP 服务器（两级 revision 校验、11 规则校验、凭据防越权与清理原子序）
  Result<ConnectorsSnapshot> saveServer(
      const compat::McpServerDraft& draft,
      std::string_view expected_revision,
      const std::optional<std::string>& existing_row_id = std::nullopt);

  // 删除非继承自定义 MCP 行（含 OAuth Grant 保护清理与非共享 ownedRefs 回收；uneditable 仅删行）
  Result<ConnectorsSnapshot> removeServer(std::string_view row_id,
                                          std::string_view expected_revision);

  // 切换自定义 MCP 行启停状态（开启后若运行期连接失败仍保持 ON 态）
  Result<ConnectorsSnapshot> setServerEnabled(std::string_view row_id,
                                              bool enabled,
                                              std::string_view expected_revision);

  // 扫描 Codex 与 Claude Code 配置文件（自动带入已加载托管连接器作为官方保留名）
  Result<proto::McpImportAllScan> scanImports();

  // 按序导入已预览勾选的外部服务器（逐项重读磁盘复算 HMAC 与归一化重名；单项失败不中止后续）
  Result<std::vector<McpImportItemOutcome>> importServers(const std::vector<McpImportPick>& picks);

  // 对指定自定义 MCP 行执行隔离探活（支持 disabled=true 与启用条目）
  Result<proto::McpProbeResult> probeServer(std::string_view row_id, std::stop_token stop = {});

  // 响应外部修改 cordis.patch.yml 后的热重载通知：同步缓存、驱动 McpManagerService 并通知 UI
  void onExternalPatchReloaded(const compat::McpPatchSnapshot& snap);

  // 注册 UI 变更通知回调（释放全部锁后触发）
  void setUiNotify(std::function<void()> cb);

private:
  Result<ConnectorsSnapshot> loadSnapshotFromDiskLocked();
  Result<ConnectorsSnapshot> saveServerLocked(
      const compat::McpServerDraft& draft,
      std::string_view expected_revision,
      const std::optional<std::string>& existing_row_id);
  Result<ConnectorsSnapshot> removeServerLocked(std::string_view row_id,
                                                std::string_view expected_revision);
  Result<ConnectorsSnapshot> setServerEnabledLocked(std::string_view row_id,
                                                    bool enabled,
                                                    std::string_view expected_revision);
  Result<void> dropGrantLocked(const compat::McpServerConfig& target,
                               const std::vector<compat::McpServerConfig>& other_rows);
  void updateCache(const ConnectorsSnapshot& snap);
  void notifyUi();

  std::shared_ptr<compat::ConfigStore> config_store_;
  std::shared_ptr<compat::CredentialStore> creds_;
  std::shared_ptr<McpManagerService> mcp_mgr_;
  std::string hmac_key_;

  // 串行写事务锁（严格遵循 ConnectorsService::serial_mu_ -> McpManagerService::mu_ 锁序）
  std::mutex serial_mu_;
  mutable std::mutex cache_mu_;
  ConnectorsSnapshot cached_snapshot_;
  std::function<void()> ui_notify_;
};

// 注册实验性内置插件 connectors（控制“插件”页中的“连接器”标签页展示，依赖 connector-runtime）
void registerConnectorsTabPlugin(PluginManager& mgr);

}  // namespace dsh::plugin
