#pragma once

#include "plugin/builtins/builtin_plugins.h"

namespace dsh::plugin {

void registerSubagentBuiltinPlugin(PluginManager& mgr, const compat::NativeUiConfig& initial_cfg);
void registerWebSearchBuiltinPlugin(PluginManager& mgr);
void registerCoreRuntimeBuiltinPlugins(PluginManager& mgr, const compat::NativeUiConfig& initial_cfg);
void registerConnectorRuntimePlugin(PluginManager& mgr, const compat::NativeUiConfig& initial_cfg);
void registerConnectorsTabPlugin(PluginManager& mgr);
void registerOfficialConnectorsPlugins(PluginManager& mgr);
void registerAutoReviewPlugin(PluginManager& mgr);
void registerWorktreePlugin(PluginManager& mgr);
void registerSessionToolsPlugins(PluginManager& mgr);
void registerObservabilityPlugins(PluginManager& mgr);
std::unique_ptr<IPlugin> createTimelineBuiltinPlugin();
void registerTerminalToolsPlugin(PluginManager& mgr);
void registerChatImportPlugin(PluginManager& mgr);
void registerPluginMarketPlugin(PluginManager& mgr);
void registerSshBuiltinPlugin(PluginManager& mgr);
void registerActionCardsPlugin(PluginManager& mgr, const compat::NativeUiConfig& initial_cfg);
void registerForgePlugin(PluginManager& mgr);
void registerBrowserUsePlugin(PluginManager& mgr);
void registerCliSubagentPlugins(PluginManager& mgr);
void registerSessionMessagingPlugin(PluginManager& mgr);
void registerSessionAutoResumePlugin(PluginManager& mgr);
void registerSidechatPlugin(PluginManager& mgr);
void registerPluginDevToolsPlugin(PluginManager& mgr);

}  // namespace dsh::plugin
