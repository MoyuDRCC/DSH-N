#pragma once

#include "ui/state/app_controller.h"
#include "ui/theme/dsh_theme.h"

#include <memory>

namespace dsh::ui {

// 渲染侧边栏底部可折叠 DeepSeek 账号通知栈（支持 info/warning/error 级别、外链按钮与单条关闭）
void renderAccountNotificationsStack(const std::shared_ptr<AppController>& ctrl,
                                     const DshPalette& pal);

}  // namespace dsh::ui
