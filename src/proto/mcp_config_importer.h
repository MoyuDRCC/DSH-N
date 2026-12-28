#pragma once

#include "base/result.h"
#include "compat/config_store.h"
#include "compat/mcp_server_validation.h"

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace dsh::proto {

enum class McpImportSource : uint8_t {
  Codex = 0,
  ClaudeCode = 1,
  KimiCode = 2,
  ZCode = 3,
  Antigravity = 4,
};

std::string_view mcpImportSourceName(McpImportSource source) noexcept;

// 配置文件读取状态（语法错误严格脱敏不附带原文）
enum class McpImportFileState : uint8_t {
  Missing = 0,
  UnreadableAccess = 1,
  UnreadableSyntax = 2,
  Read = 3,
};

// 安全阻断详情
struct McpImportBlock {
  std::string kind;    // "app-entry" | "environment" | "transport" | "entry" | "template" | "directory" | "name-taken" | "draft"
  std::string detail;  // 对应 transport 类型 / environment_id / 异常字段名 / 撞名持有者名
  std::vector<std::string> draft_problems;  // kind=="draft" 时来自 compat::validateMcpServerDraft 的问题码列表
};

// 预览层安全条目：仅含 stdio 命令行摘要（供风险弹窗展示），绝不向预览模型暴露远端 url
struct McpImportPreviewItem {
  std::string id;                   // 稳定唯一 ID：canonical JSON [source_kind, project_or_null, name]
  std::string hmac_digest;          // HMAC-SHA256(hmac_key, canonical_item_json)，用于提交时二次重扫防 TOCTOU
  McpImportSource source = McpImportSource::Codex;
  std::string name;
  std::string project_scope;        // Claude Code 本地项目作用域目录（用户作用域为空）
  std::string transport;            // "stdio" | "streamable-http"（阻断项可能为空）
  std::string stdio_command_line;   // 仅 stdio 可导入项填充命令行摘要，远程项严格为空
  bool in_source_disabled = false;  // 原配置工具中是否处于停用状态
  bool same_name_conflict = false;  // 跨多来源（Codex / Claude Code / Kimi Code / ZCode / Antigravity）存在 >= 2 个可导入归一化同名项
  bool default_selected = false;    // 未阻断 && 用户级 && !in_source_disabled && 未被前序默认项占名
  std::optional<McpImportBlock> blocked;

  bool importable() const noexcept { return !blocked.has_value(); }
};

// 后端提交用完整条目：包含安全预览项与仅在提交验签后使用的白名单 draft / McpServerConfig
struct McpImportResolvedItem {
  McpImportPreviewItem preview;
  std::optional<compat::McpServerDraft> draft;
  std::optional<compat::McpServerConfig> server;
};

// 单一来源扫描结果
struct McpImportSourceScan {
  McpImportSource source = McpImportSource::Codex;
  std::filesystem::path config_path;
  McpImportFileState state = McpImportFileState::Missing;
  std::string access_error;  // 仅 UnreadableAccess 携带简短文件系统原因；UnreadableSyntax 严格为空
  std::vector<McpImportPreviewItem> items;
  std::vector<McpImportResolvedItem> resolved;
  size_t held_count = 0;     // 与已有可编辑行同名且核心连接配置完全一致而被隐藏的服务器数量
};

// 单次全源扫描结果（同步覆盖 Codex / Claude Code / Kimi Code / ZCode / Antigravity 并完成跨来源同名冲突与 HMAC 计算）
struct McpImportAllScan {
  McpImportSourceScan codex;
  McpImportSourceScan claude_code;
  McpImportSourceScan kimi_code;
  McpImportSourceScan zcode;
  McpImportSourceScan antigravity;
};

// 路径定位：严格仅读取进程继承环境变量（CODEX_HOME / CLAUDE_CONFIG_DIR / KIMI_CODE_HOME / HOME / USERPROFILE，绝不读 .env）
std::filesystem::path locateExternalMcpConfig(McpImportSource source);

// 单次全源扫描全部支持工具的外部 MCP 配置文件：
// - 执行白名单字段提取（彻底剥离 env/headers/token/OAuth）
// - 叠加全部安全阻断规则与 compat::validateMcpServerDraft 校验
// - 计算跨来源 same_name_conflict、默认勾选与防 TOCTOU 的 HMAC-SHA256 摘要
McpImportAllScan discoverAllExternalMcpServers(
    const std::vector<compat::McpServerConfig>& existing_rows,
    const std::vector<std::string>& reserved_official_names,
    std::string_view hmac_key,
    const std::filesystem::path& codex_override_path = {},
    const std::filesystem::path& claude_override_path = {},
    const std::filesystem::path& kimi_override_path = {},
    const std::filesystem::path& zcode_override_path = {},
    const std::filesystem::path& antigravity_override_path = {});

}  // namespace dsh::proto
