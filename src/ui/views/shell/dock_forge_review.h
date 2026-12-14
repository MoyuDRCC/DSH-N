#pragma once

#include "plugin/services/forge_service.h"
#include "ui/plugin_ui/ui_plugin_host.h"
#include "ui/theme/dsh_theme.h"

#include <memory>
#include <string>

namespace dsh::ui {

// 渲染 Forge PR 列表切换栏、变更文件 Viewed 清单与代码评审提交面板（Approve / Request Changes / Comment）
void renderForgePrSwitcherBar(IUiHostBridge& bridge,
                              const std::shared_ptr<plugin::ForgeService>& svc,
                              const plugin::ForgePrView& snap,
                              const std::string& ws,
                              const DshPalette& pal);

void renderForgeReviewFilesAndSubmitSection(IUiHostBridge& bridge,
                                            const std::shared_ptr<plugin::ForgeService>& svc,
                                            const plugin::ForgePrView& snap,
                                            const std::string& ws,
                                            const DshPalette& pal);

}  // namespace dsh::ui
