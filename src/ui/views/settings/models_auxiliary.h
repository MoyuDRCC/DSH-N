#pragma once

#include "plugin/plugin_types.h"
#include "ui/state/app_controller.h"
#include "ui/theme/dsh_theme.h"

#include <memory>

namespace dsh::ui {

// 设置 → 模型页的共享辅助模型默认行；只渲染默认辅助模型与推理等级。
void renderModelsAuxiliarySection(const std::shared_ptr<AppController>& ctrl, const DshPalette& pal);

// 插件详情页的任务覆盖行：仅当插件启用且声明了任务时渲染该插件的覆盖设置。
void renderPluginAuxiliarySection(const std::shared_ptr<AppController>& ctrl,
                                  const plugin::PluginRuntimeInfo& plugin,
                                  const DshPalette& pal);

}  // namespace dsh::ui
