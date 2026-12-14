#pragma once

#include "compat/config_store.h"
#include "plugin/plugin_manager.h"

namespace dsh::plugin {

// 注册全部跨平台纯无头内置插件（供 dsh_cli、无头单测与桌面客户端共同使用，零 GUI/音频系统库依赖）
void registerHeadlessBuiltinPlugins(PluginManager& mgr, const compat::NativeUiConfig& initial_cfg);

}  // namespace dsh::plugin
