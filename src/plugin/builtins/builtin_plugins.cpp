#include "plugin/builtins/builtin_registrars.h"

namespace dsh::plugin {

void registerHeadlessBuiltinPlugins(PluginManager& mgr, const compat::NativeUiConfig& initial_cfg) {
  registerSubagentBuiltinPlugin(mgr, initial_cfg);
  registerWebSearchBuiltinPlugin(mgr);
  registerCoreRuntimeBuiltinPlugins(mgr, initial_cfg);
  registerConnectorRuntimePlugin(mgr, initial_cfg);

  registerObservabilityPlugins(mgr);
  registerAutoReviewPlugin(mgr);
  registerWorktreePlugin(mgr);

  registerTerminalToolsPlugin(mgr);
  registerChatImportPlugin(mgr);
  registerPluginMarketPlugin(mgr);
  registerSessionToolsPlugins(mgr);
  registerSshBuiltinPlugin(mgr);
  registerActionCardsPlugin(mgr, initial_cfg);
  registerForgePlugin(mgr);
  registerConnectorsTabPlugin(mgr);
  registerOfficialConnectorsPlugins(mgr);
  registerBrowserUsePlugin(mgr);
  registerCliSubagentPlugins(mgr);
  registerSessionMessagingPlugin(mgr);
  registerSessionAutoResumePlugin(mgr);
  registerSidechatPlugin(mgr);
  registerPluginDevToolsPlugin(mgr);
}

}  // namespace dsh::plugin
