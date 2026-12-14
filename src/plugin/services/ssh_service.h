#pragma once

#include "compat/ssh_host_store.h"
#include "exec/ssh/ssh_session_pool.h"

#include <memory>

namespace dsh::plugin {

// 供桌面设置中心、远程工作区目录选择器与工作台终端共享的 SSH 宿主服务
struct SshPluginService {
  std::shared_ptr<compat::SshHostStore> host_store;
  std::shared_ptr<exec::ssh::SshSessionPool> session_pool;
};

}  // namespace dsh::plugin
