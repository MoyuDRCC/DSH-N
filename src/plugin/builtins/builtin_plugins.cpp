#include "plugin/builtins/builtin_host_commands.h"
#include "plugin/builtins/builtin_registrars.h"
#include "plugin/builtins/telemetry_otel_plugin.h"

namespace dsh::plugin {

void registerHeadlessBuiltinPlugins(PluginManager& mgr, const compat::NativeUiConfig& initial_cfg) {
  if (mgr.hostServices().slash_commands) {
    registerBuiltinHostCommands(*mgr.hostServices().slash_commands, mgr.hostServices().session_mgr);
  }
  registerSubagentBuiltinPlugin(mgr, initial_cfg);
  registerWebSearchBuiltinPlugin(mgr);
  registerCoreRuntimeBuiltinPlugins(mgr, initial_cfg);
  registerConnectorRuntimePlugin(mgr, initial_cfg);

  registerObservabilityPlugins(mgr);
  registerTelemetryOtelPlugin(mgr);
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
