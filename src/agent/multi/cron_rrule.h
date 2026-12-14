#pragma once

#include "base/result.h"

#include <nlohmann/json.hpp>

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace dsh::agent {

// 对齐上游 @deepseek-ai/dsh-schedule 的七种权威时间规则定义
enum class ScheduleRuleKind : uint8_t {
  After,
  At,
  Every,
  Daily,
  Weekly,
  Cron,
  RRule,
};

struct ScheduleTimingRecord {
  std::string id;
  ScheduleRuleKind kind = ScheduleRuleKind::Every;
  std::string title;
  std::string prompt;
  int64_t after_seconds = 0;       // kind == After
  int64_t every_seconds = 60;      // kind == Every (>= 60)
  std::string local_time;          // kind == Daily | Weekly ("HH:mm:ss.SSS")
  std::string time_zone = "UTC";   // kind == Daily | Weekly | Cron | RRule
  std::vector<int> weekdays;       // kind == Weekly (1..7 升序去重)
  std::string cron_expression;     // kind == Cron
  std::string rrule_text;          // kind == RRule ("DTSTART...\nRRULE:...")
  int64_t scheduled_at_ms = 0;
  std::string scheduled_at_iso;    // 四位年份毫秒 RFC 3339 UTC

  bool isRecurring() const noexcept {
    return kind != ScheduleRuleKind::After && kind != ScheduleRuleKind::At;
  }

  nlohmann::json toStorageJson() const;
  static Result<ScheduleTimingRecord> fromStorageJson(const nlohmann::json& j);
};

struct RecurringStepResolution {
  int64_t occurrence_ms = 0;
  std::string occurrence_iso;
  std::optional<int64_t> next_scheduled_ms;
  std::optional<std::string> next_scheduled_iso;
};

std::string scheduleRuleKindName(ScheduleRuleKind k) noexcept;

// 按原版 schedule/domain.ts 规范执行 Unicode trim 与 120 UTF-16 字符上限校验
Result<std::string> normalizeScheduleTitle(std::string_view raw_title);
Result<std::string> normalizeSchedulePrompt(std::string_view raw_prompt);

// 创建并计算首次未来触发点：
// timing_spec 支持：
// - {"kind":"after", "after_seconds": N}
// - {"kind":"at", "at": "<iso>" | {"date","time","time_zone"}}
// - {"kind":"every", "every_seconds": N}
// - {"kind":"daily", "daily": {"time","time_zone"}}
// - {"kind":"weekly", "weekly": {"time","time_zone","weekdays":[...]}}
// - {"kind":"cron", "cron": {"expression","time_zone"}}
// - {"kind":"rrule", "rrule": "DTSTART...\nRRULE:..."}
Result<ScheduleTimingRecord> buildScheduleTimingRecord(
    std::string id,
    std::string_view title,
    std::string_view prompt,
    const nlohmann::json& timing_spec,
    int64_t now_ms);

// 计算周期规则在 decision_ms 时刻的 Skip-to-Latest 最新到期实例与下一未来实例
Result<RecurringStepResolution> resolveScheduleOccurrence(
    const ScheduleTimingRecord& rec,
    int64_t decision_ms);

// 恢复暂停任务或更新时间规则时计算严格晚于 now_ms 的首个实例
Result<std::optional<int64_t>> computeFirstFutureOccurrenceMs(
    const ScheduleTimingRecord& rec,
    int64_t now_ms);

}  // namespace dsh::agent
