#include "plugin/desktop/desktop_registrars.h"

namespace dsh::plugin {

void registerDesktopBuiltinPlugins(PluginManager& mgr) {
  registerComputerUsePlugin(mgr);
  registerVoiceInputPlugin(mgr);
  registerReadAloudPlugin(mgr);
}

}  // namespace dsh::plugin
