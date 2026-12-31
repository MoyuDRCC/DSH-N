#pragma once

#include "ui/state/app_controller.h"
#include "ui/theme/dsh_theme.h"
#include "ui/views/chat/composer_candidate_refresh.h"

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <string_view>

namespace dsh::ui {

// 底部输入席位互斥优先级（单一席位分发）
enum class ComposerSeatKind : uint8_t {
  ToolApproval,
  CuaFirstUse,
  CuaApproval,
  UserQuestion,
  PlanReview,
  SubagentReadOnly,
  NoWorkspaceTrigger,
  NormalComposer,
};

// 解析当前应占据底部输入席位的组件类型（SSH 主机密钥 TOFU 保留独立弹窗，不占用输入席位）
ComposerSeatKind resolveComposerSeat(const std::shared_ptr<AppController>& ctrl, bool is_hero);

// 单一互斥输入席位分发渲染（ToolApproval > CuaFirstUse > CuaApproval > UserQuestion > PlanReview > SubagentReadOnly > NoWorkspaceTrigger > NormalComposer）
void renderComposerSeat(const std::shared_ptr<AppController>& ctrl,
                        const DshPalette& pal,
                        float card_max_w,
                        bool is_hero,
                        el::Slot render_normal_composer);

// 内部共享席位外壳与标签辅助（供 composer_prompts_view.cpp 与 composer_plan_seat.cpp 共用）
void renderComposerSeatCardShell(const DshPalette& pal,
                                 bool dark,
                                 uint64_t focus_key,
                                 bool warm_warning,
                                 float card_w,
                                 el::EventFn on_event,
                                 el::Slot content,
                                 bool full_bleed = false);
void renderComposerSeatLabel(std::wstring_view text, float size, el::TokenId color,
                             int weight = 400, el::TokenId font = el::Tk::kFontBase,
                             bool ellipsis = false, el::Modifier mod = {});

// 原位实施方案审阅席位与空工作区引导席位（定义于 composer_plan_seat.cpp）
void renderPlanReviewSeat(const std::shared_ptr<AppController>& ctrl, const DshPalette& pal, float seat_w);
void renderNoWorkspaceSeat(const std::shared_ptr<AppController>& ctrl, const DshPalette& pal);

// 输入框上方附着式排队消息托盘（支持单条行内多行编辑、删除与运行中插话）
void renderComposerQueueDock(const std::shared_ptr<AppController>& ctrl,
                             const DshPalette& pal,
                             std::string_view session_id = {},
                             float inset_x = 16.f,
                             bool bottom_tuck = true,
                             const std::vector<AppController::QueuedPromptItem>* preloaded_items = nullptr);

// 输入框上方可折叠 Todo 任务进度汇总条（默认折叠，展开显示三态圆点清单）
void renderComposerTodoBar(const std::shared_ptr<AppController>& ctrl, const DshPalette& pal, float card_w);

// 图片附件放大预览灯箱弹窗
void renderAttachmentLightbox(const std::shared_ptr<AppController>& ctrl,
                              const DshPalette& pal,
                              el::State<std::wstring> lightbox_path);

// 输入框触发菜单（/ 与 @）自定义候选行（图标 + 主标题 + 英文别名 + 右对齐说明）
void renderComposerTriggerRow(const el::ui::MentionItem& item,
                              bool active,
                              const DshPalette& pal);

// 输入候选菜单打开期间按固定节拍安排下一次刷新；generation 失配、菜单关闭或组件卸载后自动停止。
void armComposerCandidateRefresh(el::State<ComposerCandidateRefreshState> refresh_state,
                                 uint64_t generation);

// 输入框上方毛玻璃浮层表面绘制参数（"+" 指令菜单与 /model、/permission 选择器共用）
struct MenuPopoverSurfaceVisual : el::VisualBase {
  el::Color bg;
  el::Color border;
  el::Color shadow_near;
  el::Color shadow_far;
  float radius = 16.f;
  float blur_sigma = 16.f;
};
std::shared_ptr<MenuPopoverSurfaceVisual> makeMenuPopoverSurfaceVisual(const DshPalette& pal, bool dark);
void drawMenuPopoverSurface(const void* raw, el::Canvas& c);

// 斜杠命令就地二级选择器（/model 与 /permission，锚定对应会话输入框卡片正上方；关闭后归还焦点）
void renderComposerCommandPopup(const std::shared_ptr<AppController>& ctrl,
                                const DshPalette& pal,
                                el::NodeRef card_anchor,
                                std::function<void()> on_focus_composer = {},
                                std::string_view anchor_session_id = {},
                                bool anchor_is_main = true);

}  // namespace dsh::ui
