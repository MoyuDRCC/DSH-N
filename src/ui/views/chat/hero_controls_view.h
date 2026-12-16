#pragma once

#include "el/ui.h"
#include "ui/state/app_controller.h"
#include "ui/theme/dsh_theme.h"

#include <functional>
#include <memory>
#include <vector>

namespace dsh::ui {

// 空白首页顶部标题行（34px 鲸鱼标识 + 26/32「探索未至之境」/分时段欢迎语 + 「预览版」胶囊角标）
void renderHeroHeadline(const std::shared_ptr<AppController>& ctrl, const DshPalette& pal);

// 新会话工作区选择器（带搜索过滤、同名路径后缀消歧、当前勾选态与吸底“添加工作区”）
void renderWorkspacePicker(const std::shared_ptr<AppController>& ctrl,
                           const DshPalette& pal,
                           float max_label_w = 360.f);

// 输入框底部权限选择器（对齐原版 仅可查看 / 工作区内修改 / 完全权限 + 高危确认弹窗）
float measurePermissionPickerWidth(const std::shared_ptr<AppController>& ctrl, bool compact);
void renderPermissionPicker(const std::shared_ptr<AppController>& ctrl,
                            const DshPalette& pal,
                            bool compact);

// 输入框底部两级下钻模型与推理强度选择器（按提供商分组、多模型搜索、当前勾选态）
float measureModelEffortPickerWidth(const std::shared_ptr<AppController>& ctrl, bool compact);
void renderModelEffortPicker(const std::shared_ptr<AppController>& ctrl,
                             const DshPalette& pal,
                             bool compact);

// 输入框底部 "+" 指令触发按钮（切换输入框上方全宽斜杠指令菜单，对齐原版 InputBar .add）
void renderComposerAddMenu(const std::shared_ptr<AppController>& ctrl,
                           const DshPalette& pal,
                           bool is_open,
                           std::function<void()> on_toggle);

// 输入框上方全宽 "+" 指令菜单浮层（对齐原版 ui-input-trigger MenuView：整宽锚定卡片正上方 4px、添加/指令分组、键盘/悬停共享高亮）
void renderComposerAddMenuOverlay(const std::shared_ptr<AppController>& ctrl,
                                  const DshPalette& pal,
                                  el::NodeRef card_anchor,
                                  el::State<bool> open_st,
                                  el::State<int> active_st,
                                  el::State<float> scroll_st,
                                  const std::vector<el::ui::MentionItem>& items,
                                  std::function<void(const el::ui::MentionItem&)> on_pick);

}  // namespace dsh::ui
