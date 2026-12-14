#pragma once

#include "el/ui.h"
#include "plugin/services/observability_services.h"
#include "ui/model/chat_models.h"
#include "ui/plugin_ui/ui_plugin_host.h"
#include "ui/theme/dsh_theme.h"

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace dsh::ui {

// 进度条视图度量（直接承接后端领域层 TimelineStore 预计算的单一事实源快照）
struct TimelineNodeMeasure {
  double progress = 0.0;
  std::string status = "pending";
  plugin::TimelineProgressParts parts;
};

inline TimelineNodeMeasure timelineTreeMeasure(const plugin::TimelineTreeView& tree) {
  return {tree.overall_progress, tree.overall_status, tree.overall_parts};
}

inline TimelineNodeMeasure timelineTaskMeasure(const plugin::TimelineTaskNode& task) {
  return {task.progress, task.status, task.parts};
}

struct TimelineDetailTarget {
  enum class Kind : uint8_t { Task, Report };
  Kind kind = Kind::Task;
  std::string tree_id;
  std::string item_id;  // task_id 或 report_id
};

struct TimelineDetailPage {
  TimelineDetailTarget target;
  float saved_scroll = 0.f;
};

struct TimelineAnnotationDraftState {
  bool open = false;
  std::wstring text;
  std::string pending_id;
  std::wstring feedback_msg;
  bool feedback_err = false;
};

// 每会话持久的时间线面板浏览状态（由托管 TimelineUiStore 管理，会话销毁时自动清理）
struct TimelineSessionUiState {
  std::string selected_tree_id;
  int active_tab = 0;  // 0 = 任务树 (tasks), 1 = 阶段报告 (reports)
  std::vector<TimelineDetailPage> detail_stack_tasks;
  std::vector<TimelineDetailPage> detail_stack_reports;
  std::unordered_map<std::string, std::unordered_set<std::string>> collapsed_by_tree;
  std::unordered_set<std::string> expanded_report_children;
  bool discussion_history_open = false;

  // 返回上一级时需要一次性恢复的滚动偏移（<0 表示无需恢复）
  float pending_restore_scroll = -1.f;

  // 倒序多层级时间标尺（Schedule）视口状态
  int focused_level = -2;  // -2 = 自动首活跃层, -1 = 均分全部列, >=0 = 聚焦指定层级
  double zoom = -1.0;      // <0 表示首次自动适配
  int64_t anchor_ms = 0;   // 0 表示跟随 live now
  double scroll_ms = 0.0;  // 距 anchor_ms 向过去的偏移毫秒
  float schedule_scroll_left = 0.f;
  std::string history_report_id;
  bool has_history_report = false;

  // 详情页按目标 key 独立保留的批注编辑器状态（打开态、草稿、幂等 ID 与反馈消息）
  std::unordered_map<std::string, TimelineAnnotationDraftState> annotation_drafts;

  // 总览卡整树工作控制报错及清理基准（状态或更新时间戳变更时自动清空）
  std::wstring plan_control_error;
  std::string plan_control_error_tree;
  std::string plan_control_error_status;
  int64_t plan_control_error_stamp = 0;

  std::wstring notice_msg;
};

// 托管时间线 UI 状态库访问与生命周期清理接口
TimelineSessionUiState& timelineSessionUiState(const std::string& session_id);
void disposeTimelineSessionUiState(const std::string& session_id);
void resetTimelineSessionToActiveRoot(const std::string& session_id);
void openTimelineTreeOrTask(IUiHostBridge& bridge,
                            const std::string& session_id,
                            const std::string& tree_id,
                            const std::string& task_id = {},
                            bool toggle_if_same_tree = false);

// 共享格式化与任务树统计工具（对齐原版 Progress.tsx / tasks.ts / periods.ts）
std::wstring formatTimelineProgressPct(double value_0_to_1, int decimals = 2);
std::wstring formatTimelineWeight(double weight);
std::wstring formatTimelineDuration(int64_t ms, bool english);
std::wstring formatTimelinePeriod(int64_t ms, bool english);
std::wstring localizeTimelineStatus(std::string_view status, bool english);
void emitTimelineStatusTag(std::string_view status, bool english);
void renderTimelineDashedEmptyBox(const DshPalette& pal, el::Modifier mod, el::Slot content);
// 悬停+点击双触发的紧凑 `?` 帮助气泡（对齐原版 Tooltip openOnClick）
void renderTimelineHelpIcon(std::wstring_view tip,
                            const DshPalette& pal,
                            float box_size = 24.f,
                            el::Placement placement = el::Placement::AboveCenter);
void cleanupTimelineStateForRemovedTree(TimelineSessionUiState& ui, const std::string& tree_id);
el::Color timelineStatusColor(std::string_view status, const DshPalette& pal) noexcept;
el::Color timelinePriorityColor(std::string_view priority, const DshPalette& pal) noexcept;
el::Color timelineLevelColor(int level, const DshPalette& pal) noexcept;

// 四态分段动画进度条（320ms 平滑宽度补间 + 阻塞斜纹 + 进行中 3s 流光 + 500ms 两阶段分项提示）
void renderTimelineProgressBar(const TimelineNodeMeasure& measure,
                               float height,
                               int decimals,
                               bool segmented,
                               bool allow_flow,
                               bool english,
                               bool dark_theme,
                               const DshPalette& pal,
                               el::Modifier mod = {},
                               bool block_row_click = false);

// 1) 聊天区 Composer 上方 36px 单行时间线胶囊条（对齐原版 TaskDock.tsx）
void renderTimelineTaskDock(IUiHostBridge& bridge,
                            const std::shared_ptr<plugin::TimelineService>& svc,
                            const DshPalette& pal);

// 2) 聊天区 timeline_tasks 富更新回执卡（对齐原版 TaskCard.tsx，支持复用调用方已解析的 tool_meta）
struct TimelineTaskReceiptSummary {
  bool valid = false;
  std::string tree_id;
  std::wstring title;
  std::wstring change_text;
};
TimelineTaskReceiptSummary extractTimelineTaskReceiptSummary(const ChatDisplayItem& item, int decimals);

// 聊天区 timeline_tasks 单行头部折叠摘要 + 右端 24×24 打开任务树按钮
void renderTimelineTaskRowHeaderInline(IUiHostBridge& bridge,
                                       const TimelineTaskReceiptSummary& rc,
                                       bool is_open,
                                       float secondary_fs,
                                       float row_lh,
                                       el::TokenId title_tok,
                                       const DshPalette& pal);

bool renderTimelineTaskCard(IUiHostBridge& bridge,
                            const std::shared_ptr<plugin::TimelineService>& svc,
                            const ChatDisplayItem& item,
                            const DshPalette& pal,
                            const nlohmann::json* pre_parsed_meta = nullptr);

// 3) 右侧 Dock 时间线主面板（TaskTree + Schedule + Details + DiscussionHistory）
void renderTimelineDockPanel(IUiHostBridge& bridge,
                             const std::shared_ptr<plugin::TimelineService>& svc,
                             const DshPalette& pal);

// 导入 / 删除检查点模态框状态（对齐原版 TreeTransfer.tsx）
enum class TimelineTransferMode : uint8_t { None = 0, Import, Remove };

struct TimelineTransferDialogState {
  TimelineTransferMode mode = TimelineTransferMode::None;
  std::string delete_tree_id;
  std::string file_name;
  std::string file_content;
  plugin::TimelineCheckpointPreview preview;
  bool continue_after = false;
  bool copy_as_new = false;
  std::wstring error_msg;
};

// 导出单棵任务树为便携 .timeline.json 文件
void exportTimelineTreeToFile(IUiHostBridge& bridge,
                              const std::shared_ptr<plugin::TimelineService>& svc,
                              const std::string& session_id,
                              const plugin::TimelineTreeView& tree,
                              std::wstring* error_out = nullptr);

// 组装与原版 actions.ts messageContext 对齐的结构化目标上下文消息头
std::string buildTimelineContextMessage(const plugin::SessionTimelineView& view,
                                        std::string_view target_kind,
                                        std::string_view tree_id,
                                        std::string_view target_id,
                                        std::string_view annotation_id,
                                        bool english);

// 共享工作控制：整树 30×30 暂停/继续按钮（含 2 分钟等待锁、…等待态、5px 橙色重试圆点与 4 态 Tooltip）
void renderTimelinePlanControlButton(IUiHostBridge& bridge,
                                     const std::shared_ptr<plugin::TimelineService>& svc,
                                     const plugin::SessionTimelineView& view,
                                     const plugin::TimelineTreeView& tree,
                                     std::string_view overall_status,
                                     const DshPalette& pal,
                                     std::function<void(std::wstring)> on_error = {});

// 共享工作控制：任务详情底栏三键（优先级 Popover + 暂停/继续控制状态机 + 讨论按钮）
void renderTimelineTaskActionBar(IUiHostBridge& bridge,
                                 const std::shared_ptr<plugin::TimelineService>& svc,
                                 const plugin::SessionTimelineView& view,
                                 const plugin::TimelineTreeView& tree,
                                 const plugin::TimelineTaskNode& task,
                                 std::string_view effective_status,
                                 bool note_open,
                                 std::function<void()> on_toggle_note,
                                 const DshPalette& pal);

// 导入 / 删除任务树模态框（对齐原版 TreeTransfer.tsx）
void renderTimelineTransferDialog(IUiHostBridge& bridge,
                                  const std::shared_ptr<plugin::TimelineService>& svc,
                                  const plugin::SessionTimelineView& view,
                                  const plugin::TimelineSnapshot& snap,
                                  TimelineSessionUiState& ui,
                                  const std::shared_ptr<TimelineTransferDialogState>& state,
                                  const DshPalette& pal);

// 内部拆分子视图（由 timeline_schedule_view.cpp / timeline_details_view.cpp 实现）
void renderTimelineScheduleTab(IUiHostBridge& bridge,
                               const plugin::SessionTimelineView& view,
                               const plugin::TimelineSnapshot& snap,
                               TimelineSessionUiState& ui,
                               std::function<void(const std::string& report_id)> on_open_report,
                               const DshPalette& pal);

void renderTimelineDetailPage(IUiHostBridge& bridge,
                              const std::shared_ptr<plugin::TimelineService>& svc,
                              const plugin::SessionTimelineView& view,
                              const plugin::TimelineSnapshot& snap,
                              TimelineSessionUiState& ui,
                              const TimelineDetailTarget& target,
                              std::function<void()> on_back,
                              std::function<void(const TimelineDetailTarget& next, float saved_scroll)> on_push,
                              const DshPalette& pal);

void renderTimelineDiscussionHistory(IUiHostBridge& bridge,
                                     const plugin::SessionTimelineView& view,
                                     TimelineSessionUiState& ui,
                                     bool english,
                                     const DshPalette& pal);

}  // namespace dsh::ui
