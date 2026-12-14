#pragma once

#include "agent/tool.h"
#include "compat/ssh_host_store.h"
#include "exec/ssh/ssh_session_pool.h"

#include <memory>
#include <vector>

namespace dsh::exec::ssh {

// 创建普通会话跨机 SSH 工具集（9 个正交工具：ssh_list_hosts / ssh_exec / ssh_read_file /
// ssh_write_file / ssh_list_search / ssh_transfer / ssh_status / ssh_disconnect / ssh_forward）
std::vector<std::shared_ptr<agent::ITool>> makeSshCrossHostTools(
    std::shared_ptr<compat::SshHostStore> host_store,
    std::shared_ptr<SshSessionPool> session_pool);

}  // namespace dsh::exec::ssh
