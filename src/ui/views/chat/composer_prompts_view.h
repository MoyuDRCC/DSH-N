#pragma once

#include "ui/state/app_controller.h"
#include "ui/theme/dsh_theme.h"

#include <cstdint>
#include <memory>
#include <string>

namespace dsh::ui {

// 底部输入席位互斥优先级（对齐原版 ConversationRoot / InputBar 单一席位分发）
enum class ComposerSeatKind : uint8_t {
  ToolApproval,
  UserQuestion,
  PlanReview,
  SubagentReadOnly,
  NoWorkspaceTrigger,
  NormalComposer,
};

// 解析当前应占据底部输入席位的组件类型（SSH 主机密钥 TOFU 保留独立弹窗，不占用输入席位）
ComposerSeatKind resolveComposerSeat(const std::shared_ptr<AppController>& ctrl, bool is_hero);

// 单一互斥输入席位分发渲染（ToolApproval > UserQuestion > PlanReview > SubagentReadOnly > NoWorkspaceTrigger > NormalComposer）
void renderComposerSeat(const std::shared_ptr<AppController>& ctrl,
                        const DshPalette& pal,
                        float card_max_w,
                        bool is_hero,
                        el::Slot render_normal_composer);

// 输入框上方可折叠排队消息槽（支持单条内联编辑、移除与全部转为插话）
void renderComposerQueueDock(const std::shared_ptr<AppController>& ctrl, const DshPalette& pal);

// 输入框上方可折叠 Todo 任务进度汇总条（默认折叠，展开显示三态圆点清单）
void renderComposerTodoBar(const std::shared_ptr<AppController>& ctrl, const DshPalette& pal);

// 图片附件放大预览灯箱弹窗
void renderAttachmentLightbox(const std::shared_ptr<AppController>& ctrl,
                              const DshPalette& pal,
                              el::State<std::wstring> lightbox_path);

// 输入框触发菜单（/ 与 @）自定义候选行（图标 + 主标题 + 英文别名 + 右对齐说明）
void renderComposerTriggerRow(const el::ui::MentionItem& item,
                              bool active,
                              const DshPalette& pal);

// 斜杠命令就地二级选择器（/model 与 /permission，锚定输入框卡片正上方；关闭后通过 on_focus_composer 归还焦点）
void renderComposerCommandPopup(const std::shared_ptr<AppController>& ctrl,
                                const DshPalette& pal,
                                el::NodeRef card_anchor,
                                std::function<void()> on_focus_composer = {});

}  // namespace dsh::ui
