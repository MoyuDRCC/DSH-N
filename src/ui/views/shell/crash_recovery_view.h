#pragma once

#include <functional>
#include <optional>
#include <string>

namespace dsh::ui {

// 原版 Desktop 致命故障恢复对话框的选择（对应 rc.4 fatal-recovery 的按钮索引）。
enum class CrashRecoveryAction : int {
  Exit = 0,
  Restart = 1,
  DisablePlugins = 2,
  GetReport = 3,
};

// 恢复面板视图模型：全部文案由调用方按 rc.4 apps/desktop/src/locale.ts 的 8 语种原文提供。
struct CrashRecoveryPanelModel {
  std::wstring title;
  std::wstring message;
  std::wstring detail;
  std::wstring exit_label;
  std::wstring restart_label;
  std::wstring disable_plugins_label;
  std::wstring get_report_label;
  bool show_disable_plugins = true;   // 监听地址被占用时原版只提供退出/重启
  bool show_get_report = true;        // 报告无法保存时原版隐藏“获取诊断报告”
};

// 按钮/关窗回调：返回有值时，在同一窗口内把视图模型替换为该值（“获取诊断报告”的提示变化）；
// 返回空表示宿主已结束交互（退出或重启），窗口随之关闭。
using CrashRecoveryActionHandler =
    std::function<std::optional<CrashRecoveryPanelModel>(CrashRecoveryAction)>;

// 在独立窗口根中渲染恢复面板；模型以 el::ui::UseState 存在视图槽位里，
// 按钮回调的模型更新只触发本窗口重组，不重建 el::App 或窗口。
void renderCrashRecoveryPanel(const CrashRecoveryPanelModel& initial_model,
                              CrashRecoveryActionHandler on_action);

}  // namespace dsh::ui
