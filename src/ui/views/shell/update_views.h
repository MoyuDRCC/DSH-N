#pragma once

#include "ui/state/app_controller.h"
#include "ui/theme/dsh_theme.h"

#include <memory>
#include <string>

namespace dsh::ui {

// 侧栏底部 28px 品牌蓝更新状态胶囊（对齐原版 DesktopUpdateIndicator，Idle 时完全隐藏不占位）
void renderDesktopUpdateIndicator(const std::shared_ptr<AppController>& ctrl, const DshPalette& pal);

// 折叠侧栏展开按钮上的 6px 品牌蓝角标数据（判断是否有待展示更新状态及对应 Tooltip 详情）
bool hasDesktopUpdateBadge(const std::shared_ptr<AppController>& ctrl) noexcept;
std::wstring formatDesktopUpdateDetail(const std::shared_ptr<AppController>& ctrl);

// 顶层更新确认与诊断弹窗（覆盖检查中 / 已最新 / 发现新版本 / 后台下载中 / 就绪安装 / 活跃任务确认 / 失败详情 / 配置异常）
void renderUpdateModals(const std::shared_ptr<AppController>& ctrl);

}  // namespace dsh::ui
