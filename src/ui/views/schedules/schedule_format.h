#pragma once

#include "agent/multi/schedule_service.h"
#include "ui/model/view_types.h"

#include <nlohmann/json.hpp>

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace dsh::ui {

enum class ScheduleFrequencyPreset : uint8_t {
  Once = 0,
  Minutely,
  Hourly,
  Daily,
  Weekly,
  Monthly,
  Advanced,
};

struct ScheduleEditorDraft {
  std::wstring title;
  std::wstring prompt;
  std::string target_kind = "new_once";  // "session" | "new_once" | "new"
  std::string session_id;
  std::string cwd;
  std::string workspace_id;

  ScheduleFrequencyPreset frequency = ScheduleFrequencyPreset::Once;
  int interval = 1;
  std::string start_date;   // "YYYY-MM-DD"
  std::string start_time;   // "HH:MM:SS"
  std::string daily_time;   // "HH:MM"
  std::string time_zone;    // IANA
  std::vector<int> weekdays;  // 1..7 升序
  int month_day = 1;
  std::string custom_rule;  // Cron 或两行 DTSTART+RRULE

  // 保留原始非引导式规则，未改动时间时避免改写
  std::optional<nlohmann::json> retained_timing;
};

struct NextRunDisplay {
  std::wstring absolute;
  std::wstring relative;
};

struct ScheduleRecommendationItem {
  const char* id;
  const wchar_t* title_zh;
  const wchar_t* title_en;
  const wchar_t* desc_zh;
  const wchar_t* desc_en;
  const wchar_t* sched_zh;
  const wchar_t* sched_en;
  const wchar_t* prompt_zh;
  const wchar_t* prompt_en;
};

const std::vector<ScheduleRecommendationItem>& officialScheduleRecommendations();

// 取计划触发点与最小投递冷却截止时间中的较晚者（不修改原始存储规则）
int64_t taskEffectiveNextRunMs(const ScheduledItemView& task) noexcept;

// 返回任务的关联会话 ID（new 类型返回最近一次投递的目标会话 ID）
std::string taskLinkedSessionId(const ScheduledItemView& task);

// 判定任务规则所用的时区（after/at/every 返回空表示无规则时区）
std::string recordRuleTimeZone(const ScheduledItemView& task);

// 格式化自然语言调度频率（完整覆盖 7 种规则 + Vixie 5 段 Cron 描述 + RRULE 引导识别）
std::wstring formatScheduleFrequency(const ScheduledItemView& task,
                                     bool en,
                                     std::string_view system_tz,
                                     bool omit_system_tz = true);

// 从 schedule_create 工具结果 JSON 构造自然语言频率（用于轮尾卡片回退展示）
std::wstring formatScheduleFrequencyFromJson(const nlohmann::json& j,
                                             bool en,
                                             std::string_view system_tz);

// 格式化「绝对时间 + (相对倒计时)」对
NextRunDisplay formatNextRunParts(int64_t target_ms, int64_t now_ms, bool en);

// 格式化投递历史时间戳（在任务时区内显示，跨年时附带年份）
std::wstring formatDeliveryTimestamp(std::string_view utc_iso,
                                     std::string_view rule_tz,
                                     bool en);

// 格式化冷却解锁时刻（当日 HH:mm:ss，跨日附带月日）
std::wstring formatAvailableAtTime(int64_t target_ms, int64_t now_ms, bool en);

// 格式化时区友好显示名（UTC+08:00 · Asia/Shanghai [（系统）]）
std::wstring formatTimeZoneOptionLabel(std::string_view tz_name,
                                       std::string_view system_tz,
                                       int64_t at_ms,
                                       bool en,
                                       bool mark_system = true);

class AppController;

// 格式化任务的目标运行位置（仅新建会话目标有显示文案）
std::wstring formatScheduleTargetLabel(const std::shared_ptr<AppController>& ctrl,
                                       const ScheduledItemView& task);

// 任务引用的目标工作区已不存在
bool scheduleTargetWorkspaceMissing(const std::shared_ptr<AppController>& ctrl,
                                    const ScheduledItemView& task);

// 表单草稿构造、校验、差异补丁与 CAS 冲突合并
ScheduleEditorDraft makeNewScheduleDraft(std::string_view default_workspace_id);
ScheduleEditorDraft makeDraftFromTask(const ScheduledItemView& task);
agent::ScheduleTargetSpec scheduleTargetFromDraft(const ScheduleEditorDraft& draft,
                                                  const ScheduledItemView* original);
std::string buildRRuleFromDraft(const ScheduleEditorDraft& draft, bool interval_from_now);
nlohmann::json buildTimingSpecFromDraft(const ScheduleEditorDraft& draft, bool interval_from_now);
bool isDraftDirtyVsNew(const ScheduleEditorDraft& draft, const ScheduleEditorDraft& initial);
bool isDraftDirtyVsBase(const ScheduleEditorDraft& draft, const ScheduleEditorDraft& base);
bool isDraftDirtyVsTask(const ScheduleEditorDraft& draft, const ScheduledItemView& task);
agent::ScheduleService::EditPatch buildEditPatchFromDraft(const ScheduleEditorDraft& draft,
                                                          const ScheduledItemView& original,
                                                          bool interval_from_now);
// 返回空串表示有效，"incomplete" 表示必填项未完，其余为本地化错误文案
std::wstring validateScheduleDraft(const ScheduleEditorDraft& draft,
                                   bool validate_timing,
                                   bool en);
ScheduleEditorDraft reapplyScheduleDraftOnConflict(const ScheduleEditorDraft& draft,
                                                   const ScheduledItemView& latest,
                                                   const agent::ScheduleService::EditPatch& local_changes);

// 将毫秒时间戳格式化为指定时区的 YYYY-MM-DD / HH:MM:SS
void splitInstantInZone(int64_t utc_ms,
                        std::string_view tz_name,
                        std::string& out_date,
                        std::string& out_time);

// 跨页签/切页持久化的单任务草稿与运行记录分页状态
struct ScheduleDraftEntry {
  bool initialized = false;
  ScheduleEditorDraft draft;
  ScheduleEditorDraft base_draft;
  ScheduleEditorDraft initial_new_draft;
  std::string base_updated_at;
  std::wstring error;
  bool conflict = false;
  agent::ScheduleService::EditPatch conflict_local_changes;
  std::wstring active_tab = L"rules";

  std::vector<agent::ScheduleDeliveryEntry> history_records;
  bool history_loaded = false;
  bool history_has_more = false;
  bool history_pruned = false;
  bool history_unavailable = false;
  std::string history_synced_updated_at;
  std::unordered_set<std::string> expanded_prompts;
};

struct ScheduleDraftStore {
  std::unordered_map<std::string, ScheduleDraftEntry> entries;

  ScheduleDraftEntry& entry(const std::string& key) { return entries[key]; }
  void erase(const std::string& key) { entries.erase(key); }
};

}  // namespace dsh::ui
