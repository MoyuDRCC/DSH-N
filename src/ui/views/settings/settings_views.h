#pragma once

#include "ui/state/app_controller.h"
#include "ui/theme/dsh_theme.h"

#include <functional>
#include <memory>
#include <string_view>

namespace dsh::ui {

// 双栏设置中心总入口（实现于 settings_dialog.cpp）
void renderSettingsDialog(const std::shared_ptr<AppController>& ctrl);

// 账号登录与状态页（实现于 settings_account_view.cpp）
void renderAccountSection(const std::shared_ptr<AppController>& ctrl, const DshPalette& pal);

// 通用设置页与共享行/高危权限确认弹窗（实现于 settings_general_view.cpp）
void renderSettingsHairline(const DshPalette& pal);
void renderSettingsFlatRow(const DshPalette& pal,
                           std::wstring_view title,
                           std::wstring_view description,
                           el::Slot control,
                           bool with_divider = true,
                           bool secondary_desc = false);
void renderFullAccessRiskDialog(const std::shared_ptr<AppController>& ctrl,
                                bool open,
                                bool for_new_sessions,
                                std::function<void()> on_cancel,
                                std::function<void()> on_confirm);
void renderGeneralSection(const std::shared_ptr<AppController>& ctrl, const DshPalette& pal);

// 模型与提供商管理页（实现于 models_view.cpp）
void renderModelsSection(const std::shared_ptr<AppController>& ctrl, const DshPalette& pal);

// Agent 预设配置页与新会话首屏预设胶囊（实现于 settings_presets_view.cpp）
void renderSettingsPresetsSection(const std::shared_ptr<AppController>& ctrl, const DshPalette& pal);
void renderHeroPresetSeat(const std::shared_ptr<AppController>& ctrl,
                          const DshPalette& pal,
                          float max_label_w = 188.f);

// SSH 远程主机配置与连接测试页（实现于 settings_ssh_view.cpp）
void renderSettingsSshSection(const std::shared_ptr<AppController>& ctrl, const DshPalette& pal);

// 独立快捷键速查与自定义编辑模态框（实现于 settings_shortcuts_modal.cpp）
void renderShortcutsModal(const std::shared_ptr<AppController>& ctrl);

}  // namespace dsh::ui
