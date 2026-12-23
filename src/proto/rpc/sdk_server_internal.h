#pragma once

#include "proto/rpc/sdk_server.h"

namespace dsh::proto::rpc::detail {

// SDK 权限预设名 → 沙箱模式（请求处理与会话恢复共用）。
inline std::optional<agent::SandboxMode> parsePermissionModePreset(std::string_view mode) noexcept {
  if (mode == "read-only" || mode == "readonly") return agent::SandboxMode::ReadOnly;
  if (mode == "workspace-write" || mode == "default") return agent::SandboxMode::WorkspaceWrite;
  if (mode == "danger-full-access" || mode == "bypassPermissions" || mode == "full-access") {
    return agent::SandboxMode::DangerFullAccess;
  }
  return std::nullopt;
}

}  // namespace dsh::proto::rpc::detail
