#pragma once

#include "base/result.h"

#include <string>
#include <string_view>
#include <vector>

namespace dsh::compat {

class CredentialStore;
struct McpServerConfig;

// 生成 MCP 凭据引用键名：按 `MCP_${server}_${field}`.toUpperCase().replace(/[^A-Z0-9_]/g, '_') 归一化
std::string makeMcpCredentialRef(std::string_view server, std::string_view field);

// 展开字符串中的 `${credential:([A-Za-z_][A-Za-z0-9_]*)}` 模板：
// 缺失凭据时返回 ErrorDomain::Credential, code="MISSING_CREDENTIAL"，message 仅含缺失 ref 名称（绝不泄露任何明文）
Result<std::string> resolveCredentialTemplates(std::string_view raw, const CredentialStore& creds);

// 校验字符串中所有 `${...}` 片段均为合法 `${credential:REF}` 模板（防残缺模板被静默按字面量发送）
Result<void> validateCredentialTemplateSyntax(std::string_view raw, std::string_view where = {});

// 判断字符串是否包含任意 `${...}` 模板表达式（等价于 `/\$\{[^}]*\}/`）
bool containsTemplateExpr(std::string_view s) noexcept;

// 严格匹配 `^\$\{credential:([A-Za-z_][A-Za-z0-9_]*)\}$`
bool isExactCredentialTemplate(std::string_view val, std::string* out_ref = nullptr) noexcept;

// 严格匹配 `^Bearer \$\{credential:([A-Za-z_][A-Za-z0-9_]*)\}$`
bool isExactBearerCredentialHeader(std::string_view val, std::string* out_ref = nullptr) noexcept;

// 按出现顺序提取单个字符串中全部合法 `${credential:REF}` 引用的键名
std::vector<std::string> extractCredentialRefsFromString(std::string_view s);

// 去重并按顺序提取 McpServerConfig 全部可展开字段（url/headers/command/args/env/cwd）引用的凭据键名
std::vector<std::string> extractMcpServerCredentialRefs(const McpServerConfig& cfg);

// 提取属于指定 server 命名空间前缀（makeMcpCredentialRef(server_name, "")）的凭据引用列表
std::vector<std::string> extractOwnedMcpCredentialRefs(std::string_view server_name,
                                                       const McpServerConfig& cfg);

}  // namespace dsh::compat
