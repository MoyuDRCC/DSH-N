#pragma once

#include "ui/state/app_controller.h"

#include <memory>

namespace dsh::ui {

// 渲染「自动化任务」一级主页面（对齐原版 TaskManagerPage.tsx：左列表+8 官方推荐模板，右 47% 详情/手动创建）
void renderScheduleManagerView(const std::shared_ptr<AppController>& ctrl,
                               el::State<double> last_drag_click);

}  // namespace dsh::ui
