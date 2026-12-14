#pragma once

#include "plugin/plugin_manager.h"

namespace dsh::plugin {

// 注册桌面宿主专属硬件驱动插件（桌面计算机操控 CUA 与原生麦克风语音输入，隔离于 dsh_plugin_desktop 目标）
void registerDesktopBuiltinPlugins(PluginManager& mgr);

}  // namespace dsh::plugin
