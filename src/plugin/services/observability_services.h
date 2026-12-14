#pragma once

#include "compat/session_types.h"

#include <nlohmann/json.hpp>

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace dsh::plugin {

// ---- 1. Timeline 时间线与任务跟踪服务 ----
// 分段进度条四态加权分项（单一事实源，与原版 tasks.ts ProgressParts 对齐）
struct TimelineProgressPart {
  double fraction = 0.0;
  int leaves = 0;
  std::vector<std::string> titles;  // 至多保留 6 条用于 5 项预览 + 省略号
};

struct TimelineProgressParts {
  TimelineProgressPart done;
  TimelineProgressPart active;
  TimelineProgressPart pending;
  TimelineProgressPart blocked;
};

struct TimelineTaskRevision {
  int64_t at_ms = 0;
  std::string title;
  std::string description;
  std::string status;
  double progress = 0.0;
  double previous_progress = -1.0;  // <0 表示首次创建
  double done_units = 0.0;
  double total_units = 1.0;
  double weight = 1.0;
  std::string note;
  std::string details_preview;
  std::string priority;
};

struct TimelineTaskNode {
  std::string id;
  std::string parent;
  std::string title;
  std::string description;
  std::string status;  // "pending" | "active" | "done" | "paused" | "blocked" | "retired"
  double progress = 0.0;  // 精确加权完成度 [0.0, 1.0]，非 done 组节点上限 0.9999
  int progress_percent = 0;
  double weight = 1.0;
  double done_units = 0.0;
  double total_units = 1.0;
  std::string mode = "serial";
  std::string note;
  std::string detail;
  std::string priority;            // 显式优先级："" | "P0" | "P1" | "P2" | "P3"
  std::string effective_priority;  // 沿祖先链继承后的实际生效优先级
  int64_t created_ms = 0;
  int64_t updated_ms = 0;
  bool is_group = false;
  TimelineProgressParts parts;     // 预计算的四态加权分项
  std::vector<TimelineTaskRevision> history;
};

struct TimelineReportEntry {
  std::string id;
  int level = 0;
  int64_t start_ms = 0;
  int64_t end_ms = 0;
  int64_t timestamp_ms = 0;
  std::string source = "model";  // "model" | "no-activity"
  int tool_count = 0;
  int covered = 0;
  int64_t work_ms = 0;
  int64_t period_ms = 0;
  std::string policy;
  std::vector<std::string> children;
  std::string summary;
  std::vector<std::string> highlights;
  std::vector<std::string> uncertainties;
  std::vector<std::string> user_actions;
};

struct TimelineAnnotationEntry {
  std::string id;
  std::string target_kind;  // "tree" | "task" | "report"
  std::string tree_id;
  std::string target_id;    // task_id / report_id / tree_id
  std::string text;
  std::string reply;
  std::string control_action;    // "" | "pause" | "resume"
  std::string control_delivery;  // "" | "sending" | "accepted" | "unknown"
  std::string control_outcome;   // "" | "applied" | "completed" | "unavailable" | "answered" | "superseded"
  int64_t control_outcome_at_ms = 0;
  int64_t created_ms = 0;
  int64_t replied_ms = 0;
};

struct TimelineTreeView {
  std::string id;
  std::string title;
  std::string description;
  std::string overall_status = "pending";
  double overall_progress = 0.0;  // [0.0, 1.0]，非 done 根上限 0.9999
  int overall_percent = 0;
  TimelineProgressParts overall_parts;
  int leaf_total = 0;
  int leaf_done = 0;
  int64_t created_ms = 0;
  int64_t updated_ms = 0;
  int64_t last_task_update_ms = 0;
  std::vector<TimelineTaskNode> tasks;
};

struct SessionTimelineView {
  std::string session_id;
  std::string active_tree_id;
  std::string active_tree_title;
  double overall_progress = 0.0;  // [0.0, 1.0]
  int overall_percent = 0;
  bool has_turn = false;
  std::string error;
  std::vector<TimelineTaskNode> tasks;
  std::vector<TimelineTreeView> trees;
  std::vector<TimelineReportEntry> reports;
  std::vector<TimelineAnnotationEntry> annotations;
  std::optional<std::pair<std::string, nlohmann::json>> pending_import;  // prepared: true 导入单槽缓存，待 import-ready 应用
};

struct TimelineSnapshot {
  std::string language = "ui";
  int progress_decimals = 2;
  bool segmented_progress = true;
  bool replace_todo = true;
  bool auto_open_sidebar = true;
  int reminder_iterations = 24;
  bool reports_enabled = true;
  std::vector<int64_t> report_periods_ms = {900000, 3600000, 14400000};  // 默认 15m / 1h / 4h
  std::string task_prompt;
  std::string summary_prompt;
  std::vector<std::string> level_prompts;
  std::unordered_map<std::string, SessionTimelineView> by_session;
};

struct TimelineControlResult {
  TimelineAnnotationEntry annotation;
  bool should_dispatch = false;  // 仅当新建控制请求且对账后仍待确认时为 true
  std::string error;
};

struct TimelineImportResult {
  std::string tree_id;
  bool reused = false;
  std::vector<std::string> resume_task_ids;
  std::string continuation_prompt;
  std::string error;
};

struct TimelineRemoveResult {
  bool removed = false;
  bool draft = false;
  std::string notification_prompt;
  std::string error;
};

struct TimelineCheckpointPreview {
  bool ok = false;
  std::string title;
  int task_count = 0;
  double progress = 0.0;
  std::string error;
};

// 校验并解析待导入检查点 JSON 摘要（供导入弹窗预览标题、任务数与当前进度，含 2 MiB 校验）
TimelineCheckpointPreview previewTimelineCheckpointJson(std::string_view json_content);

class TimelineService {
public:
  virtual ~TimelineService() = default;
  virtual std::shared_ptr<const TimelineSnapshot> snapshot() const = 0;
  virtual void restoreSessionRecords(
      std::string_view session_id,
      const std::vector<std::pair<std::string, nlohmann::json>>& records,
      bool has_turn = false) = 0;
  virtual void setUiNotify(std::function<void()> cb) = 0;
  virtual void setFirstTreeNotify(std::function<void(std::string)> cb) = 0;
  virtual void setSessionDisposedNotify(std::function<void(std::string)> cb) = 0;

  // 用户交互动作：选择任务树、优先级设置、批注、工作控制（含 2 分钟防重与对账）、检查点导入导出与删除
  virtual void selectTree(std::string_view session_id, std::string_view tree_id) = 0;
  virtual bool setTaskPriority(std::string_view session_id,
                               std::string_view tree_id,
                               std::string_view task_id,
                               std::string_view priority) = 0;
  virtual std::string addAnnotation(std::string_view session_id,
                                    std::string_view target_kind,
                                    std::string_view tree_id,
                                    std::string_view target_id,
                                    std::string_view text,
                                    std::string_view explicit_id = {}) = 0;
  virtual TimelineControlResult addControlRequest(std::string_view session_id,
                                                  std::string_view target_kind,
                                                  std::string_view tree_id,
                                                  std::string_view task_id,
                                                  std::string_view action,
                                                  std::string_view text,
                                                  std::string_view explicit_id = {}) = 0;
  virtual void recordControlDelivery(std::string_view session_id,
                                     std::string_view annotation_id,
                                     std::string_view delivery) = 0;
  virtual TimelineImportResult importTreeJson(std::string_view session_id,
                                              std::string_view json_content,
                                              bool copy_as_new,
                                              bool continue_work = false) = 0;
  virtual std::string exportTreeJson(std::string_view session_id, std::string_view tree_id) const = 0;
  virtual TimelineRemoveResult removeTree(std::string_view session_id,
                                          std::string_view tree_id,
                                          bool draft_only = false) = 0;
};

// ---- 2. 会话原始事件诊断 (Session Inspector) 服务 ----
struct InspectorEventRow {
  uint64_t seq = 0;
  int64_t time_ms = 0;
  int turn = 0;
  int step = 0;
  std::string type;
  bool surface_op = false;
  bool on_active_surface = false;
  std::string summary;
  std::string raw_json;
};

class SessionInspectorService {
public:
  virtual ~SessionInspectorService() = default;
  virtual std::vector<InspectorEventRow> inspectEvents(
      const std::vector<compat::SessionEvent>& events) const = 0;
};

// ---- 3. 思考过程机器翻译 (CoT Translation) 服务 ----
class CotTranslationService {
public:
  virtual ~CotTranslationService() = default;
  virtual std::optional<std::string> findCached(uint64_t item_id) const = 0;
  virtual std::optional<std::string> findCachedForText(
      std::string_view session_id, uint64_t item_id, std::string_view reasoning_text, bool ui_english) const = 0;
  virtual bool isTranslating(uint64_t item_id) const = 0;
  virtual std::optional<std::string> lastError(uint64_t item_id) const = 0;
  virtual void translateAsync(uint64_t item_id, std::string reasoning_text) = 0;
  virtual void translateForSessionAsync(
      std::string session_id, uint64_t item_id, std::string reasoning_text, bool ui_english) = 0;
  virtual void retry(
      std::string session_id, uint64_t item_id, std::string reasoning_text, bool ui_english) = 0;
  virtual void hydrateSessionEvents(
      std::string_view session_id, const std::vector<compat::SessionEvent>& events) = 0;
  virtual void setUiNotify(std::function<void()> cb) = 0;
};

}  // namespace dsh::plugin
