#pragma once

#include "ui/model/session_activity_hub.h"
#include "ui/state/app_controller.h"
#include "ui/theme/dsh_icons.h"
#include "ui/theme/dsh_theme.h"

#include <memory>
#include <string_view>

namespace dsh::ui {

namespace detail {
DshIcon iconForSessionPanelSection(std::string_view sec_id) noexcept;
void renderSessionPanelContent(const std::shared_ptr<AppController>& ctrl,
                               const DshPalette& pal,
                               const SessionPanelSnapshot& snap,
                               float panel_w,
                               float max_h);
// 变更请求分栏：登录状态行、PR/MR 卡片流、>3 折叠。
void renderSessionPanelChangeRequests(const std::shared_ptr<AppController>& ctrl,
                                      const DshPalette& pal,
                                      const SessionPanelSection& sec,
                                      float panel_w);
}  // namespace detail

// 判断当前主聊天区是否满足会话面板停靠条件（需满足 center_w - content_w - 32 >= 348）
bool canDockSessionPanel(const std::shared_ptr<AppController>& ctrl);

// 关闭浮层后把键盘焦点还给会话岛切换器（按窗口隔离，下一帧节点仍存活时生效）。
void restoreSessionPanelToggleFocus(bool keyboard);

// 计算停靠态会话面板向右侧预留的平移量（不压缩正文宽度，利用左侧余量整体左移留出 348px 通道）
float sessionPanelEndInset(const std::shared_ptr<AppController>& ctrl);

// 计算带同频动效守卫的当前帧平移量（仅同一会话且停靠空间未变时点击开关播 160ms 过渡，其余场景瞬时落位）
float resolveAnimatedSessionPanelEndInset(const std::shared_ptr<AppController>& ctrl);

// 渲染会话标题栏首位按钮：面板收起且存在运行中活动时自动展开为“会话岛（Session Island）”
void renderSessionIslandToggle(const std::shared_ptr<AppController>& ctrl, const DshPalette& pal);

// 渲染停靠态会话面板（位于 Stack 顶右层，不压缩聊天区宽度且背景穿透滚动/点击）
void renderSessionPanelDocked(const std::shared_ptr<AppController>& ctrl, const DshPalette& pal);

// 渲染空间不足时的 280px 按需浮层会话面板（不移动对话正文与输入框）
void renderSessionPanelOverlay(const std::shared_ptr<AppController>& ctrl, const DshPalette& pal);

}  // namespace dsh::ui
