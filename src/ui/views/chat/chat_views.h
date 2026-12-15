#pragma once

#include "ui/state/app_controller.h"
#include "ui/theme/dsh_theme.h"

#include <functional>
#include <memory>
#include <vector>

namespace dsh::ui {

// 对话主视图区与会话顶栏（实现于 chat_center_view.cpp / chat_header_view.cpp）
void renderChatCenter(const std::shared_ptr<AppController>& ctrl, el::State<double> last_drag_click);
void renderChatSessionHeader(const std::shared_ptr<AppController>& ctrl,
                             const DshPalette& pal,
                             const std::wstring& dock_shortcut);

// 单条对话消息与思考块（实现于 chat_item_view.cpp / chat_process_view.cpp）
void renderChatItem(const std::shared_ptr<AppController>& ctrl,
                    const ChatDisplayItem& item,
                    const DshPalette& pal,
                    bool ignore_fold_guard = false);
float resolveSecondaryFontSize(float body_fs) noexcept;
void renderTurnProcessItem(const std::shared_ptr<AppController>& ctrl,
                           const ChatDisplayItem& item,
                           const DshPalette& pal,
                           float body_fs);
void renderProcessGroupItem(const std::shared_ptr<AppController>& ctrl,
                            const ChatDisplayItem& item,
                            const DshPalette& pal,
                            float body_fs);
void renderReasoningItem(const std::shared_ptr<AppController>& ctrl,
                         const ChatDisplayItem& item,
                         const DshPalette& pal,
                         float body_fs,
                         float secondary_fs);
void renderContextInjectionItem(const std::shared_ptr<AppController>& ctrl,
                                const ChatDisplayItem& item,
                                const DshPalette& pal,
                                float body_fs,
                                float secondary_fs);
void renderSystemPromptItem(const std::shared_ptr<AppController>& ctrl,
                            const ChatDisplayItem& item,
                            const DshPalette& pal,
                            float body_fs,
                            float secondary_fs);
void renderModelRetryItem(const std::shared_ptr<AppController>& ctrl,
                          const ChatDisplayItem& item,
                          const DshPalette& pal,
                          float body_fs,
                          float secondary_fs);
struct StreamingTailState {
  bool has_live_group = false;
  bool has_stream_reasoning = false;
  bool show_stream_reasoning = false;
  bool has_stream_text = false;
};
StreamingTailState inspectStreamingTailState(const AppController& ctrl);
void renderStreamingTailRow(const std::shared_ptr<AppController>& ctrl,
                            const DshPalette& pal,
                            const std::vector<size_t>& visible_indices);

// 首屏欢迎页、消息输入框卡片与底部上下文计量栏（实现于 composer_view.cpp / chat_center_view.cpp）
void renderSendErrorBanner(const std::shared_ptr<AppController>& ctrl, const DshPalette& pal);
void renderComposerCard(const std::shared_ptr<AppController>& ctrl,
                        const DshPalette& pal,
                        float max_w,
                        bool is_hero);
void renderComposerStatusDock(const std::shared_ptr<AppController>& ctrl, const DshPalette& pal);
void renderWelcomeHero(const std::shared_ptr<AppController>& ctrl, const DshPalette& pal);

// 富工具调用卡片、轮末变更文件汇总、用量明细浮层与交付物网格（实现于 tool_card_view.cpp / chat_cards_view.cpp）
void renderDiffStatBadges(int added,
                          int removed,
                          float font_size,
                          bool highlighted,
                          bool show_zero = false,
                          int weight = 400,
                          float left_pad = 4.f);
void renderToolCallItem(const std::shared_ptr<AppController>& ctrl,
                        const ChatDisplayItem& item,
                        const DshPalette& pal,
                        float body_fs,
                        float secondary_fs);
float measureTurnUsagePopoverWidth(const std::shared_ptr<AppController>& ctrl,
                                   const TurnUsageBreakdown& ub);
void renderTurnUsagePopoverContent(const std::shared_ptr<AppController>& ctrl,
                                   const TurnUsageBreakdown& ub,
                                   const DshPalette& pal);
void renderTurnChangedFilesCard(const std::shared_ptr<AppController>& ctrl,
                                int turn,
                                const std::vector<ChangedFileEntry>& files,
                                const DshPalette& pal);
void renderTurnDeliverablesGrid(const std::shared_ptr<AppController>& ctrl,
                                const std::vector<DeliverableFileItem>& files,
                                const DshPalette& pal);

// 左侧轮次刻度轨与悬停预览跳转器（实现于 turn_navigator_view.cpp）
void renderTurnNavigator(const std::shared_ptr<AppController>& ctrl,
                         const DshPalette& pal,
                         int active_turn,
                         float panel_end_inset,
                         std::function<void(const TurnNavItem&)> on_navigate);

}  // namespace dsh::ui
