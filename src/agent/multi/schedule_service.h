#pragma once

#include "agent/multi/cron_rrule.h"
#include "agent/multi/subagent.h"
#include "agent/wakeup_driver.h"
#include "agent/workspace/workspace_registry.h"
#include "base/event_bus.h"
#include "base/result.h"

#include <nlohmann/json.hpp>

#include <condition_variable>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace dsh::agent {

struct ScheduleConfig {
  int delivery_history_days = 30;
  int delivery_history_records = 200;
  int new_session_interval_sec = 60;
};

struct ScheduleDeliveryLimits {
  int new_session_interval_sec = 60;
  int delivery_history_days = 30;
  int delivery_history_records = 200;
};

struct ScheduleTargetSpec {
  std::string kind = "session";  // "session" | "new_once" | "new"
  std::string session_id;
  // 请求态为 cwd；存储态为 legacy create.cwd 或 destination.directory.cwd
  std::optional<std::string> create_cwd;
  std::optional<std::string> create_preset;
  // 空串表示尚未解析的创建/编辑请求；存储态为 legacy|workspace|directory|default
  std::string destination_kind;
  // 请求态 workspaceId；存储态 destination.workspaceId
  std::optional<std::string> workspace_id;

  // 上游 scheduleTaskSchema.strict 形状：仅写入 destination 或 legacy create 字段
  nlohmann::json toStoredJson() const;
  // 上游 publicTarget 展开：管理 API/模型工具输出用，不回写存储
  nlohmann::json toPublicJson() const;
  static Result<ScheduleTargetSpec> fromStoredJson(const nlohmann::json& j, std::string_view task_id);
};

struct ScheduleDeliveryEntry {
  std::string scheduled_at;
  std::string delivered_at;
  std::string message_id;
  std::string target_session_id;
  std::string prompt;
};

struct ScheduleDeliveryHistoryPage {
  std::string task_id;
  std::vector<ScheduleDeliveryEntry> records;  // 按时间倒序（最新在前）
  bool earlier_records_unavailable = false;
  bool earlier_records_pruned = false;
  int retention_days = 30;
  int retention_records = 200;
  std::optional<std::string> next_before;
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
  std::optional<nlohmann::json> pending_delivery;

  // 动态运行时准入态（读取快照时由 ScheduleService 填充）
  bool execution_active = false;
  int64_t delivery_floor_ends_at_ms = 0;

  // UI 与摘要便捷投影字段
  int interval_sec = 60;
  int runs_done = 0;
  bool recurring = true;
  bool paused = false;
  bool finished = false;
  std::string status;

  nlohmann::json toModelViewJson() const;
};

// EventBus 通知：定时调度列表或运行时占位态发生变更（供桌面端 UI 实时同步刷新）
struct SchedulesChangedNotice {};

// 兼容读取 v1/v2、严格写入 storages/schedule.json v3 的全功能七态日程服务
class ScheduleService {
public:
  ScheduleService(std::filesystem::path storages_dir,
                  std::shared_ptr<EventBus> bus = nullptr,
                  ScheduleConfig config = {});
  ~ScheduleService();

  void bindWakeupDriver(std::weak_ptr<ISessionWakeupDriver> driver);
  void setTriggerHandler(LocalScheduler::TriggerCallback cb);
  void setArchivedSessionChecker(std::function<bool(std::string_view)> checker);
  void loadFromDisk(std::string_view default_session_id = "default", bool start_timer = true);
  void stop();

  // 查询调用者会话所属工作区 id（供日程工具按 workspaceId 映射创建目标）
  std::optional<std::string> workspaceIdForSession(std::string_view session_id) const;

  ScheduleDeliveryLimits deliveryLimits() const noexcept;

  // 标准创建接口（支持 7 种时间规则与 3 种投递目标）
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

  // 游标分页读取单个任务的投递历史（最新在前，limit 1..100）
  Result<ScheduleDeliveryHistoryPage> history(std::string_view task_id,
                                              int limit = 20,
                                              std::optional<std::string_view> before_message_id = std::nullopt) const;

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

  // 立即手动触发一次指定日程（遵守执行占位与最小间隔冷却，不移动原有计划时间）
  Result<ScheduleRecord> runNow(std::string_view task_id);

  // 外部事件源向活跃自动化任务投递观测输入（最大 10 MiB JSON，不消耗计划时间点）
  Result<void> submit(std::string_view task_id, std::string_view observation_text);

  // 原子批量清除所有已结束（ended）任务，返回实际删除条数
  int deleteInactive();

  // 会话归档联动：查询指向该会话的活跃任务 / 停止并移除指向该会话的活跃任务
  std::vector<ScheduleRecord> activeTasksForSession(std::string_view session_id) const;
  int stopSessionTasks(std::string_view session_id);

  bool onTaskTriggered(std::string_view task_id);

  static std::string renderSingleReminderFraming(std::string_view id,
                                                 std::string_view prompt,
                                                 std::string_view scheduled_at_iso);
  static std::string renderBatchReminderFraming(
      const std::vector<std::tuple<std::string, std::string, std::string>>& items);
  static std::string renderSourceReminderFraming(std::string_view id,
                                                 std::string_view prompt,
                                                 std::string_view scheduled_at_iso,
                                                 std::string_view source_text);

private:
  struct SubGuard {
    std::mutex mu;
    ScheduleService* owner = nullptr;
  };

  static void syncProjectionFields(ScheduleRecord& r);
  static std::string revisedUpdatedAtIso(std::string_view prev_iso, int64_t now_ms);
  static void appendReceiptAndPrune(ScheduleRecord& r,
                                    ScheduleDeliveryEntry entry,
                                    const ScheduleConfig& cfg);
  static bool timingRulesEquivalent(const ScheduleTimingRecord& a, const ScheduleTimingRecord& b);

  void populateRuntimeFieldsLocked(ScheduleRecord& r, int64_t now_ms) const;
  int64_t nextAdmissionAtMsLocked(const ScheduleRecord& r) const;
  bool isSessionArchived(std::string_view session_id) const;
  std::shared_ptr<WorkspaceRegistry> workspaceRegistry() const;
  // 将请求态创建值映射为存储态 destination，并校验字段组合/空串
  Result<ScheduleTargetSpec> resolveRequestTarget(const ScheduleTargetSpec& request) const;
  // 校验目标可用性：create/edit 缺失 workspace -> invalid_rule；投递缺失 -> workspace/not-found
  Result<void> validateWorkspaceTarget(const ScheduleTargetSpec& target, bool for_delivery) const;
  Result<void> validateTarget(const ScheduleTargetSpec& target,
                              const std::shared_ptr<ISessionWakeupDriver>& driver,
                              bool for_delivery) const;
  // 把已装载/已初始化的存储目标解析为新建会话目标（含 legacy 目录的唯一工作区兜底）
  Result<WakeupDestination> resolveDeliveryDestination(
      const ScheduleTargetSpec& target,
      const std::shared_ptr<const WorkspaceRegistrySnapshot>& snapshot) const;
  struct WorkspaceDirectoryMatch {
    bool inspected = false;
    std::vector<std::string> workspace_ids;
  };
  WorkspaceDirectoryMatch workspacesStartingIn(
      const std::shared_ptr<const WorkspaceRegistrySnapshot>& snapshot,
      std::string_view directory) const;
  // 上游 adoptWorkspaceTargets：每进程成功执行一次，仅改写 legacy create.cwd 且唯一匹配的行
  void tryAdoptWorkspaceTargets();
  // 新建目标在首次投递前持久化 pendingDelivery.targetSessionId，写失败不改内存
  Result<std::string> ensurePendingDelivery(std::string_view task_id, std::string_view expected_updated_at);
  void reconcileIdleSlots() const;
  void onSessionMaybeIdle(std::string_view session_id);
  void notifyInvolvedSessions(const ScheduleRecord& task,
                              std::string_view actor_session_id,
                              std::string_view change_kind);
  std::string formatNewSessionTitle(const ScheduleRecord& task, int64_t now_ms) const;
  Result<ScheduleRecord> deliverNow(std::string_view task_id,
                                    std::optional<std::string_view> observation_text);
  void ensureWorkerStartedLocked();
  void timerLoop();
  Result<void> persistRecordsLocked(const std::vector<ScheduleRecord>& records) const;
  void notifyChanged() const;

  std::filesystem::path storages_dir_;
  std::shared_ptr<EventBus> bus_;
  ScheduleConfig config_;
  std::weak_ptr<ISessionWakeupDriver> wakeup_driver_;
  LocalScheduler::TriggerCallback legacy_trigger_cb_;
  std::function<bool(std::string_view)> is_session_archived_;

  std::shared_ptr<SubGuard> sub_guard_ = std::make_shared<SubGuard>();
  Subscription bg_turn_sub_;
  Subscription sess_event_sub_;
  Subscription session_stop_sub_;

  mutable std::mutex mu_;
  std::condition_variable cv_;
  std::vector<ScheduleRecord> items_;
  mutable std::unordered_map<std::string, std::string> executing_tasks_;  // task_id -> target_session_id
  std::unordered_set<std::string> in_flight_deliveries_;                  // 正在投递中的任务集合（防并发重复投递）
  std::unordered_map<std::string, int64_t> retry_after_ms_;
  std::unordered_map<std::string, int> failure_counts_;
  std::thread worker_;
  bool started_ = false;
  bool stopping_ = false;
  bool corrupt_storage_on_load_ = false;
  bool targets_adopted_ = false;
};

}  // namespace dsh::agent
