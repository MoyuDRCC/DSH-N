#pragma once

#include <functional>
#include <optional>
#include <string>
#include <vector>

namespace dsh::ui {

// 致命故障恢复对话框的选择（按钮索引）。
enum class CrashRecoveryAction : int {
  Exit = 0,
  Restart = 1,
  DisablePlugins = 2,
  GetReport = 3,
  RevealCredentials = 4,
  ResetCredentials = 5,
  RetryCredentialsReset = 6,
  ConfirmReset = 7,
  CancelReset = 8,
};

// 恢复面板的一个按钮：label 与动作由调用方按失败类型排列。
struct CrashRecoveryButton {
  std::wstring label;
  CrashRecoveryAction action = CrashRecoveryAction::Exit;
  bool primary = false;  // 默认按钮（回车/主强调）
};

// 恢复面板视图模型：全部文案由调用方按 8 语种原文提供。
struct CrashRecoveryPanelModel {
  std::wstring title;
  std::wstring message;
  std::wstring detail;
  std::vector<CrashRecoveryButton> buttons;  // 按界面从左到右排列，含默认按钮标记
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
