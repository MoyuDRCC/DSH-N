#pragma once

#include "agent/agent_hooks.h"
#include "agent/session_manager.h"

#include <memory>

namespace dsh::plugin {

// 在全局 SlashCommandRegistry 注册 6 条规范内置 Host 命令（goal / plan / feedback / compact / permission / export），
// 供 CLI、SDK RPC 与桌面端共享元数据真源及非 UI 端默认处理器
void registerBuiltinHostCommands(agent::SlashCommandRegistry& registry,
                                 std::shared_ptr<agent::SessionManager> session_mgr = nullptr);

}  // namespace dsh::plugin
