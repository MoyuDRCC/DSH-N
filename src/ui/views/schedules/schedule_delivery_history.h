#pragma once

#include "ui/state/app_controller.h"
#include "ui/theme/dsh_theme.h"
#include "ui/views/schedules/schedule_format.h"

#include <memory>
#include <string_view>

namespace dsh::ui {

// 渲染轻提示横幅（支持 info / warn / danger 三种语义底色与可选右侧操作按钮）
void renderScheduleNoticeBanner(const DshPalette& pal,
                                el::Color accent_col,
                                std::wstring_view text,
                                std::wstring_view action_label = {},
                                std::function<void()> on_action = {});

// 渲染「任务运行记录」垂直时间轴（含游标分页、去重、指令折叠展开与保留期说明）
void renderScheduleDeliveryHistory(const std::shared_ptr<AppController>& ctrl,
                                   const DshPalette& pal,
                                   const ScheduledItemView& task,
                                   ScheduleDraftEntry& entry,
                                   el::State<bool> retention_info_open);

}  // namespace dsh::ui
