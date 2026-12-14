#pragma once

#include "compat/config_store.h"

#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace dsh::compat {

// 自定义 MCP 表单中的单条 env / header 键值行（密文行保留原凭据引用，留空不改密文）
struct McpDraftRow {
  std::string key;
  std::string value;
  bool secret = false;
  std::optional<std::string> ref;
};

// 供 compat / proto / plugin / ui 零环共享的自定义 MCP 编辑草稿模型
struct McpServerDraft {
  std::string name;
  std::string transport = "streamable-http";  // "stdio" | "streamable-http"
  std::string command;
  std::vector<std::string> args;
  std::string cwd;
  std::string url;
  std::string auth = "none";                  // "none" | "token" | "oauth"
  std::string token;
  std::optional<std::string> token_ref;
  std::string oauth_client_id;
  std::string oauth_scope;
  std::string oauth_credential_key;           // 已有条目自定义 OAuth credentialKey（保留原值并豁免 name-oauth）
  std::vector<McpDraftRow> env;
  std::vector<McpDraftRow> headers;
};

struct McpDraftProblem {
  std::string code;
  std::string detail;
};

struct McpDraftSecret {
  std::string ref;
  std::string value;
};

// 构造新建服务器默认草稿（streamable-http + auth=none + 零动态行）
McpServerDraft makeEmptyMcpServerDraft();

// 校验服务器名称是否满足 `^[A-Za-z0-9_-]{1,32}$`
bool isValidMcpServerName(std::string_view name) noexcept;

// 校验 OAuth 凭据键段是否满足 `^[a-z][a-z0-9-]*$`
bool isValidMcpOAuthServerName(std::string_view name) noexcept;

// 完整执行 11 条自定义 MCP 草稿校验规则（与原版 server-form.ts 100% 对齐）：
// name-invalid / name-taken / row-key-missing / row-key-reserved / row-key-duplicate /
// row-secret-missing / command-missing / url-invalid / token-missing / name-oauth / authorization-header
std::vector<McpDraftProblem> validateMcpServerDraft(
    const McpServerDraft& draft,
    const std::vector<std::string>& existing_server_names,
    const std::vector<std::string>& reserved_official_names = {});

// 将已落盘 McpServerConfig 转换为表单草稿：
// 仅严格匹配 `Bearer ${credential:REF}` 的 Authorization 请求头提升为 auth="token"，明文保留在 headers 中
McpServerDraft draftFromMcpServerConfig(const McpServerConfig& cfg);

// 将表单草稿编译为 McpServerConfig，保留 prev_opt 未编辑字段（tool_loading/超时/preserved_yaml_lines/row_id 等），
// 并经 out_new_secrets 输出本次需新写入 CredentialStore 的密钥对
McpServerConfig buildMcpServerConfigFromDraft(
    const McpServerDraft& draft,
    const std::optional<McpServerConfig>& prev_opt,
    std::vector<McpDraftSecret>* out_new_secrets = nullptr);

}  // namespace dsh::compat
