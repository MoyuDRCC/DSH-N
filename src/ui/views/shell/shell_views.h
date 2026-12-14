#pragma once

#include "ui/state/app_controller.h"
#include "ui/theme/dsh_theme.h"

#include <memory>

namespace dsh::plugin {
class ForgeService;
}  // namespace dsh::plugin

namespace dsh::ui {

// 渲染 DSH-N 原生三栏桌面工作台（实现于 workbench_view.cpp）
void renderWorkbench(const std::shared_ptr<AppController>& ctrl);

// 左侧导航栏与工作区树（实现于 sidebar_view.cpp / sidebar_workspace_tree.cpp）
struct HoverCardGroupState;
struct SidebarScrollHandoff;
void renderSidebar(const std::shared_ptr<AppController>& ctrl, el::State<double> last_drag_click);
void renderSidebarWorkspaceTree(const std::shared_ptr<AppController>& ctrl,
                                const DshPalette& pal,
                                float scrollbar_opacity,
                                const std::shared_ptr<SidebarScrollHandoff>& handoff = nullptr,
                                const std::shared_ptr<HoverCardGroupState>& hc_group = nullptr);
void renderFloatingToastOverlay(const std::shared_ptr<AppController>& ctrl, const DshPalette& pal);

// 一级全屏主页面：插件中心与定时任务中心（实现于 pages_view.cpp）
void renderPluginsCenter(const std::shared_ptr<AppController>& ctrl, el::State<double> last_drag_click);
void renderSchedulesCenter(const std::shared_ptr<AppController>& ctrl, el::State<double> last_drag_click);

// 右侧多标签分栏工作台、顶层浮窗层、三模式文件导航与审查页签（实现于 dock_view.cpp / dock_file_navigator.cpp / dock_review_view.cpp）
void renderDockWorkbench(const std::shared_ptr<AppController>& ctrl,
                         el::State<double> last_drag_click,
                         bool effective_fullscreen = false,
                         bool auto_fullscreen = false);
void renderDockFloatOverlay(const std::shared_ptr<AppController>& ctrl, const DshPalette& pal);
void renderDockGuideTab(const std::shared_ptr<AppController>& ctrl,
                        const DshPalette& pal,
                        const el::dock::DockTab& tab,
                        el::dock::PaneId owner_pane);
void renderDockTerminalTab(const std::shared_ptr<AppController>& ctrl,
                           const DshPalette& pal,
                           const el::dock::DockTab& tab,
                           el::dock::PaneId owner_pane);
void renderFileTreeBody(const std::shared_ptr<AppController>& ctrl,
                        const DshPalette& pal,
                        el::dock::PaneId pane_id,
                        el::dock::TabId replace_tab = {},
                        std::function<void()> on_file_opened = {},
                        bool always_show_search = false);
void renderFilePreviewWithNavigator(const std::shared_ptr<AppController>& ctrl,
                                    const DshPalette& pal,
                                    el::dock::PaneId pane_id,
                                    el::dock::TabId current_tab_id,
                                    el::Slot preview_body);
void renderCompactionPreviewDockTab(const std::shared_ptr<AppController>& ctrl,
                                    const DshPalette& pal,
                                    const el::dock::DockTab& tab);
void renderTurnDiffReviewDockTab(const std::shared_ptr<AppController>& ctrl,
                                 const DshPalette& pal,
                                 const el::dock::DockTab& tab);
void renderOfficeDocumentPreview(const std::shared_ptr<AppController>& ctrl,
                                 const OpenFileTab& ft,
                                 const DshPalette& pal);
void renderForgeDockTab(IUiHostBridge& bridge,
                        const std::shared_ptr<plugin::ForgeService>& svc,
                        const DshPalette& pal);
void renderForgeReviewDockTab(const std::shared_ptr<AppController>& ctrl,
                              const DshPalette& pal,
                              const el::dock::DockTab& tab);

// 全局辅助弹窗（实现于 modals_view.cpp / ssh_workspace_modal.cpp）
void renderAuxModals(const std::shared_ptr<AppController>& ctrl);
void renderSshWorkspaceModal(const std::shared_ptr<AppController>& ctrl);

}  // namespace dsh::ui
