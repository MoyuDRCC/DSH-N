#pragma once

#include "agent/session_manager.h"

#include <nlohmann/json.hpp>

#include <memory>
#include <string_view>

namespace dsh::compat {
class SshHostStore;
}

namespace dsh::exec::ssh {
class SshSessionPool;
}

namespace dsh::plugin::host_query {

// workspaceFiles 只读文件接口依赖的会话与执行主机能力；SSH 能力缺失时远端主机不可用。
struct WorkspaceFilesContext {
  std::shared_ptr<agent::SessionManager> sessions;
  std::shared_ptr<compat::SshHostStore> ssh_hosts;
  std::shared_ptr<exec::ssh::SshSessionPool> ssh_pool;
};

// workspaceFiles: scopeOf/list/stat/read/readBytes/search 的只读实现。
// location 携带 hostId 与绝对路径；目录操作限制在会话当前主机绑定的根内，文件操作只校验主机与路径。
// 方法名后缀取自 workspace-files API，错误 message 以 workspace-file/* 开头。
nlohmann::json workspaceFiles(const WorkspaceFilesContext& ctx,
                              std::string_view action,
                              const nlohmann::json& params);

// session.search: query 去首尾空白后 1..500 个 UTF-16 单元、禁止 NUL，最多 20 条、摘要最多 240 码点。
nlohmann::json searchSessions(const std::shared_ptr<agent::SessionManager>& sessions,
                              const nlohmann::json& params);

}  // namespace dsh::plugin::host_query
