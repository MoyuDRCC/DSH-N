#pragma once

#include "compat/cordis_mcp_patch.h"

#include <cstddef>
#include <string>
#include <string_view>
#include <vector>

namespace dsh::compat::cordis_mcp_detail {

inline constexpr std::string_view kDefaultMcpRowModule = "@deepseek-ai/dsh-mcp-manager/server";

std::vector<std::string> splitLines(std::string_view text);

// MCP 行与 override 配置的 YAML 渲染（供继承基线写回与最小覆盖共用）
void appendMcpConfigYaml(std::vector<std::string>& out, int ci, const McpServerConfig& s);
void appendMcpInsertEntry(std::vector<std::string>& out, int entry_indent, const McpServerConfig& s);
void appendInheritedOverrideSection(std::vector<std::string>& out, const McpServerConfig& row,
                                    bool emit_disabled, bool emit_config);
void emitOverrideWithUpdatedDisabled(std::vector<std::string>& out,
                                     const std::vector<std::string>& lines,
                                     size_t begin, size_t clean_end, size_t range_end,
                                     bool want_disabled, bool emit_disabled_line);

}  // namespace dsh::compat::cordis_mcp_detail
