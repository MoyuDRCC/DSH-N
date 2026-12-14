#pragma once

#include "ui/state/app_controller.h"
#include "ui/theme/dsh_theme.h"

#include <functional>
#include <memory>

namespace dsh::ui {

// 执行轨迹时间轴视图（实现于 trajectory_view.cpp）
void renderTrajectoryTab(const std::shared_ptr<AppController>& ctrl, const DshPalette& pal);

// 轨迹节点多标签检查器侧栏（实现于 trajectory_inspector_view.cpp）
void renderTrajectoryInspectorPane(const std::shared_ptr<AppController>& ctrl,
                                   const TrajectoryRow& row,
                                   const DshPalette& pal,
                                   std::function<void()> on_close);

// 智能体团队协作菜单项、风险确认弹窗与顶栏子代理任务胶囊（实现于 team_panel_view.cpp）
void renderModelMenuTeamRow(const std::shared_ptr<AppController>& ctrl,
                            const DshPalette& pal,
                            std::function<void()> on_open_pane);
void renderModelMenuTeamPane(const std::shared_ptr<AppController>& ctrl,
                             const DshPalette& pal,
                             std::function<void()> on_back,
                             std::function<void()> on_dismiss_popover);
void renderTeamDisableConfirmModal(const std::shared_ptr<AppController>& ctrl);
void renderSessionTeamAndSubagentsChip(const std::shared_ptr<AppController>& ctrl,
                                       const DshPalette& pal);

}  // namespace dsh::ui
