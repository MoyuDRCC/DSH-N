#pragma once

#include "ui/state/app_controller.h"
#include "ui/theme/dsh_theme.h"

#include <memory>

namespace dsh::ui {

// 渲染统一会话状态面板中的后台作业区块（Live/Settled 分组、按需终端输出预览、1s 实时计时、两段式 3s armed 终止按钮）
void renderJobsSection(const std::shared_ptr<AppController>& ctrl,
                       const DshPalette& pal,
                       bool in_dock = false);

// 查询当前会话运行中的后台作业数量（用于顶栏状态徽章计数）
int countRunningSessionJobs(const std::string& session_id);

}  // namespace dsh::ui
