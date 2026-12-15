#pragma once

#include "ui/state/app_controller.h"
#include "ui/theme/dsh_theme.h"
#include "ui/views/schedules/schedule_format.h"

#include <memory>
#include <string>

namespace dsh::ui {

// 渲染任务名称、指令、投递目标与运行时间规则表单（新建与编辑共用）
void renderScheduleEditorFields(const std::shared_ptr<AppController>& ctrl,
                                const DshPalette& pal,
                                const ScheduledItemView* task,
                                const std::string& draft_key,
                                ScheduleEditorDraft& draft,
                                bool read_only);

}  // namespace dsh::ui
