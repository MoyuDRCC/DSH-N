#pragma once

#include "ui/state/app_controller.h"
#include "ui/theme/dsh_theme.h"

#include <memory>

namespace dsh::ui {

// 渲染会话自动续跑恢复确认卡片与续跑结果横幅（短时崩溃保护时等待用户决定，正常自动续跑后展示结果）
void renderAutoResumeBanner(const std::shared_ptr<AppController>& ctrl,
                            const DshPalette& pal,
                            float content_width,
                            float end_inset = 0.f);

}  // namespace dsh::ui
