#pragma once

#include "compat/config_store.h"
#include "compat/credentials.h"
#include "net/http_transport.h"
#include "proto/mcp_oauth.h"

#include <cstdint>
#include <memory>
#include <optional>
#include <stop_token>
#include <string>
#include <vector>

namespace dsh::proto {

// 单次隔离探活结果（对齐原版 probeServer：阶段化诊断 + 工具名上限截断 + 结构化鉴权/凭据缺失标识）
struct McpProbeResult {
  bool ok = false;
  std::string stage;  // "connect" | "list"
  std::vector<std::string> tool_names;
  bool truncated = false;
  int64_t duration_ms = 0;
  std::string error;
  std::optional<McpAuthorizationReason> auth_reason;
  bool missing_credentials = false;
};

// 隔离探活单个 MCP 服务器：
// - 建立独立临时连接（绝不注册工具，支持对 disabled=true 或启用条目探活）
// - 共享总时间预算（默认 10s）、最多 16 页分页、最多返回 512 个原始工具名
// - 过期且可刷新的 OAuth 令牌会顺带被动刷新并写盘，绝不弹浏览器
McpProbeResult probeMcpServer(
    const compat::McpServerConfig& cfg,
    std::shared_ptr<net::IHttpTransport> http,
    std::shared_ptr<compat::CredentialStore> creds,
    std::stop_token stop = {},
    int64_t timeout_ms = 10'000);

}  // namespace dsh::proto
