#pragma once

#include "plugin/desktop/desktop_builtins.h"

namespace dsh::plugin {

void registerComputerUsePlugin(PluginManager& mgr);
void registerVoiceInputPlugin(PluginManager& mgr);
void registerReadAloudPlugin(PluginManager& mgr);

}  // namespace dsh::plugin
