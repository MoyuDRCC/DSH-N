#pragma once

#include "ui/state/app_controller.h"
#include "ui/theme/dsh_theme.h"

#include <memory>
#include <string>
#include <string_view>

namespace dsh::ui {

// 剥离流式或已完成回答中的 ```action-card 围栏块，返回供 Markdown 渲染的纯净正文
std::wstring stripActionCardFencesForDisplay(const std::wstring& raw_markdown, bool is_streaming);

// 在主会话 Assistant 消息下方渲染交互式动作推荐卡片（enable_official_plugin / create_personalized_page）
void renderAssistantActionCards(const std::shared_ptr<AppController>& ctrl,
                                const ChatDisplayItem& item,
                                const DshPalette& pal);

// 轮次回答点赞/点踩反馈弹窗（顶层渲染，避免嵌套在 VirtualList 行内引发视口遮挡）
void renderTurnFeedbackDialog(const std::shared_ptr<AppController>& ctrl, const DshPalette& pal);

// 聊天区全视口文件拖入蒙层（DropOverlay）与划词浮动引用工具栏（基于 elcpp OLE 拖入与选区查询 API）
void renderChatDropAndSelectionOverlays(const std::shared_ptr<AppController>& ctrl, const DshPalette& pal);

}  // namespace dsh::ui
