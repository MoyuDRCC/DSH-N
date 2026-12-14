#pragma once

#include "ui/state/app_controller.h"
#include "ui/theme/dsh_theme.h"

#include <memory>

namespace dsh::ui {

// 渲染外部插件贡献的会话主区顶栏标签条（chat.header_bar，支持多标签插件、鼠标滚轮横向滚动与尾部操作钮）
void renderChatPluginHeaderBar(const std::shared_ptr<AppController>& ctrl, const DshPalette& pal);

// 渲染外部插件贡献的聊天区右上角悬浮状态卡（chat.corner_overlay，垂直堆叠 gap=8px、默认至多展开 1 张）
void renderChatPluginCornerOverlays(const std::shared_ptr<AppController>& ctrl,
                                    const DshPalette& pal,
                                    float panel_end_inset);

}  // namespace dsh::ui
