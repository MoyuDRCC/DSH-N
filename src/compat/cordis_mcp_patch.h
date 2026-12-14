#pragma once

#include "base/result.h"
#include "compat/config_store.h"

#include <filesystem>
#include <string>
#include <string_view>
#include <unordered_set>
#include <vector>

namespace dsh::compat {

// 判断插件 ID 是否属于 7 个官方连接器之一（feishu/wecom/dingtalk/tencent-meeting/notion/tencent-docs/linear）
bool isOfficialConnectorPluginId(std::string_view plugin_id) noexcept;

// 判断顶层配置段是否属于连接器共享配置（7 个官方连接器或 upstream-skills，config 仅来自 cordis.patch.yml）
bool isSharedConnectorConfigSectionId(std::string_view section_id) noexcept;

// 计算 MCP 服务器行快照的规范 SHA-256 revision（覆盖 [row_id, config, disabled, inherited]）
std::string computeMcpPatchRevision(const std::vector<McpServerConfig>& rows);

// 层叠读取 $DSH_HOME/cordis.patch.yml（inherited=true）+ $DSH_HOME/profiles/desktop/cordis.patch.yml
// （- insert: 标 inherited=false，再叠加后续顶层 - id: <row_id> 的 disabled/config override）
Result<McpPatchSnapshot> loadLayeredMcpPatch(const std::filesystem::path& home_patch_path,
                                             const std::filesystem::path& desktop_patch_path);

// 按层叠规则写回 $DSH_HOME/profiles/desktop/cordis.patch.yml（调用方必须已持有 state_mu_ 与 FileLock）：
// - 新增写 - insert:（mcp-server-<name>）；
// - 编辑/开关 inherited 行写顶层 - id: override；
// - 编辑/开关非 inherited 行原位更新 - insert: 并清理同 row_id 陈旧顶层 override；
// - 删除非 inherited 行连带清除所有同 row_id 顶层 override；
// - uneditable 整块与未识别 YAML 子块字节级无损保留。
Result<void> writeLayeredMcpPatch(const std::filesystem::path& home_patch_path,
                                  const std::filesystem::path& desktop_patch_path,
                                  const std::vector<McpServerConfig>& desired_rows);

// 解析 cordis.patch.yml 中 7 个官方连接器（及 upstream-skills）顶层配置段到 NativeUiConfig::plugins[<id>].config
void parseOfficialConnectorConfigsFromPatch(
    const std::filesystem::path& patch_path,
    NativeUiConfig& cfg,
    std::unordered_set<std::string>* out_disabled_connectors = nullptr);

}  // namespace dsh::compat
