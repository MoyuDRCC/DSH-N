#pragma once

#include "agent/multi/cron_rrule.h"
#include "agent/multi/subagent.h"
#include "agent/wakeup_driver.h"
#include "base/event_bus.h"
#include "base/result.h"

#include <nlohmann/json.hpp>

#include <condition_variable>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <vector>

namespace dsh::agent {

struct ScheduleTargetSpec {
  std::string kind = "session";  // "session" | "new_once" | "new"
  std::string session_id;
  std::optional<std::string> create_cwd;
  std::optional<std::string> create_preset;

  nlohmann::json toJson() const;
  static ScheduleTargetSpec fromJson(const nlohmann::json& j, std::string_view task_id);
};

struct ScheduleDeliveryEntry {
  std::string scheduled_at;
  std::string delivered_at;
  std::string message_id;
  std::string target_session_id;
  std::string prompt;
};

struct ScheduleRecord {
  std::string id;
  std::string session_id;  // target.sessionId（kind=="new" 时为空）
  std::string title;
  std::string prompt;
  ScheduleTimingRecord timing;
  ScheduleTargetSpec target;
  std::vector<std::string> involved_session_ids;
  std::string raw_status = "active";  // "active" | "paused" | "ended"
  std::string created_at_iso;
  std::string updated_at_iso;
  std::vector<ScheduleDeliveryEntry> delivery_history;
  bool earlier_records_unavailable = false;
  bool earlier_records_pruned = false;
  std::optional<nlohmann::json> pending_delivery;  // 原样保留原版 schedule.json 的在途 pendingDelivery

  // UI 与摘要便捷投影字段
  int interval_sec = 60;
  int max_runs = 0;
  int runs_done = 0;
  bool recurring = true;
  bool paused = false;
  bool finished = false;
  std::string status;  // 人类可读状态文案

  nlohmann::json toModelViewJson() const;
};

// EventBus 通知：定时调度列表发生变更（供桌面端 UI 实时同步刷新）
struct SchedulesChangedNotice {};

// 兼容上游 storages/schedule.json (v2) 的全功能七态日程服务（支持 Skip-to-Latest、500ms 合并投递与冷会话唤醒）
class ScheduleService {
public:
  ScheduleService(std::filesystem::path storages_dir, std::shared_ptr<EventBus> bus = nullptr);
  ~ScheduleService();

  void bindWakeupDriver(std::weak_ptr<ISessionWakeupDriver> driver);
  void setTriggerHandler(LocalScheduler::TriggerCallback cb);
  void loadFromDisk(std::string_view default_session_id = "default");
  void stop();

  // 标准 v2 创建接口（支持 after / at / every / daily / weekly / cron / rrule 七种规则与三种 target）
  Result<ScheduleRecord> createTyped(std::string title,
                                     std::string prompt,
                                     const nlohmann::json& timing_spec,
                                     const ScheduleTargetSpec& target,
                                     std::string_view creator_session_id = {});

  // 便捷创建重载（供简单秒级延迟/间隔调用）
  Result<ScheduleRecord> create(std::string session_id,
                                std::string prompt,
                                int delay_or_interval_sec,
                                bool recurring,
                                std::string title = {},
                                int max_runs = 0);

  std::vector<ScheduleRecord> list(std::optional<bool> active_filter = std::nullopt) const;
  std::optional<ScheduleRecord> view(std::string_view task_id) const;

  struct EditPatch {
    std::optional<std::string> title;
    std::optional<std::string> prompt;
    std::optional<nlohmann::json> timing_spec;
    std::optional<ScheduleTargetSpec> target;
    std::optional<int> interval_sec;
    std::optional<bool> recurring;
    std::optional<bool> paused;
    std::optional<std::string> expected_updated_at;
    bool remove = false;
  };
  Result<std::optional<ScheduleRecord>> edit(std::string_view task_id,
                                             const EditPatch& patch,
                                             std::string_view editor_session_id = {});

  // 立即手动触发一次指定日程（不移动原有下次计划时间）
  Result<ScheduleRecord> runNow(std::string_view task_id);

  bool onTaskTriggered(std::string_view task_id);

  static std::string renderSingleReminderFraming(std::string_view id,
                                                 std::string_view prompt,
                                                 std::string_view scheduled_at_iso);
  static std::string renderBatchReminderFraming(
      const std::vector<std::tuple<std::string, std::string, std::string>>& items);

private:
  static void syncProjectionFields(ScheduleRecord& r);
  void ensureWorkerStartedLocked();
  void timerLoop();
  void persistLocked() const;
  void notifyChanged() const;

  std::filesystem::path storages_dir_;
  std::shared_ptr<EventBus> bus_;
  std::weak_ptr<ISessionWakeupDriver> wakeup_driver_;
  LocalScheduler::TriggerCallback legacy_trigger_cb_;

  mutable std::mutex mu_;
  std::condition_variable cv_;
  std::vector<ScheduleRecord> items_;
  std::unordered_map<std::string, int64_t> retry_after_ms_;
  std::unordered_map<std::string, int> failure_counts_;
  std::thread worker_;
  bool started_ = false;
  bool stopping_ = false;
  bool corrupt_storage_on_load_ = false;
};

}  // namespace dsh::agent
