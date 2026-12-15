#pragma once

#include "el/dock/model.h"
#include "ui/state/app_controller.h"
#include "ui/theme/dsh_theme.h"

#include <functional>
#include <memory>
#include <string>

namespace dsh::ui {

struct ScheduleDetailViewOpts {
  // task_id 为空且 create_mode=true 表示内联手动创建；task_id 非空但未找到时展示「任务不存在」状态
  std::string task_id;
  bool create_mode = false;
  bool compact_dock_header = false;  // 右侧 Dock 页签模式（37px 顶栏，隐藏关闭按钮）
  int64_t now_ms = 0;                // 由外层传入当前时间戳，避免静默期自旋定时器
  std::function<void()> on_close;
  std::function<void(const std::string& created_id)> on_created;
  std::function<void(const std::string& deleted_id)> on_deleted;
};

// 渲染完整任务详情与内联编辑器（复用于自动化中心右侧 47% 详情栏与右侧 Dock 任务页签）
void renderScheduleDetailView(const std::shared_ptr<AppController>& ctrl,
                              const DshPalette& pal,
                              const ScheduleDetailViewOpts& opts);

// 右侧 Dock `schedule-task` 页签入口
void renderScheduleDockTab(const std::shared_ptr<AppController>& ctrl,
                           const DshPalette& pal,
                           const el::dock::DockTab& tab);

}  // namespace dsh::ui
