#pragma once

#include "plugin/services/browser_service.h"
#include "ui/state/app_controller.h"
#include "ui/theme/dsh_theme.h"
#include "ui/views/shell/browser_visual_overlay.h"

#include <memory>
#include <string_view>

namespace dsh::ui {

// 右侧浏览器顶栏 AI 操控与人机接管控制条（支持暂停 / 人工接管 / 继续 / 急停，兼容 DComp 与 HWND 模式）
void renderBrowserToolbarControlBar(const std::shared_ptr<AppController>& ctrl,
                                    const DshPalette& pal,
                                    std::string_view owner_session_id,
                                    const std::shared_ptr<BrowserVisualState>& visual_state,
                                    bool compact);

// 右侧栏折叠且当前会话存在活跃浏览器操控/接管态时，在聊天画布右下角呈现轻量悬浮状态胶囊
// 通过 visible 参数开关渲染以保证外层 Key 内 usePaintTick Hook 顺序稳定
void renderCollapsedBrowserMiniPill(const std::shared_ptr<AppController>& ctrl,
                                    const DshPalette& pal,
                                    bool visible = true);

}  // namespace dsh::ui
