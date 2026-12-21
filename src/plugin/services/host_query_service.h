#pragma once

#include "agent/session_manager.h"

#include <nlohmann/json.hpp>

#include <memory>
#include <string_view>

namespace dsh::plugin::host_query {

// rc.4 workspaceFiles: scopeOf/list/stat/read/readBytes/search 的只读实现（路径限定在会话工作区根内）。
// 方法名后缀取自 rc.4 packages/api/workspace-files/src/index.ts，错误 message 以 workspace-file/* 开头。
nlohmann::json workspaceFiles(const std::shared_ptr<agent::SessionManager>& sessions,
                              std::string_view action,
                              const nlohmann::json& params);

// rc.4 session.search: query 去首尾空白后 1..500 个 UTF-16 单元、禁止 NUL，最多 20 条、摘要最多 240 码点。
nlohmann::json searchSessions(const std::shared_ptr<agent::SessionManager>& sessions,
                              const nlohmann::json& params);

}  // namespace dsh::plugin::host_query
