#pragma once

#include "proto/mcp_config_importer.h"

#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace dsh::proto::importer_detail {

// 适配器阶段解析出的原始条目（仅含白名单字段，绝不含 env / headers / token / OAuth）
struct FoundRawServer {
  std::string name;
  std::string project_scope;
  bool disabled = false;
  std::string transport;  // "stdio" | "streamable-http"
  std::string command;
  std::vector<std::string> args;
  std::string cwd;
  std::string url;
  std::optional<McpImportBlock> blocked;
};

struct ParseAdapterResult {
  bool syntax_ok = true;
  std::vector<FoundRawServer> servers;
};

std::string trimAsciiWhitespace(std::string_view sv);

// 解析 Codex config.toml：严格校验语法并白名单提取 command/args/cwd/url/enabled/environment_id
ParseAdapterResult parseCodexTomlRaw(std::string_view raw_text);

// 解析 Claude Code .claude.json：严格脱敏语法错并白名单提取用户级与项目级服务器
ParseAdapterResult parseClaudeCodeJsonRaw(std::string_view raw_text);

// 解析 Kimi Code mcp.json：白名单提取 mcpServers，校验 transport/executor/environment_id
ParseAdapterResult parseKimiCodeJsonRaw(std::string_view raw_text);

// 解析 ZCode config.json：白名单提取 mcp.servers，兼容 enabled/enable 与 http/remote/streamableHttp
ParseAdapterResult parseZCodeJsonRaw(std::string_view raw_text);

// 解析 Antigravity mcp_config.json：空文件视为 0 项，白名单提取 mcpServers 的 command/args/cwd、url/serverUrl 与 disabled
ParseAdapterResult parseAntigravityJsonRaw(std::string_view raw_text);

}  // namespace dsh::proto::importer_detail
