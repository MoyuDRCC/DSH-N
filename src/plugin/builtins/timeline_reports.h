#pragma once

#include "agent/session_manager.h"
#include "base/thread_pool.h"
#include "compat/config_store.h"
#include "compat/session_types.h"
#include "llm/provider.h"
#include "llm/auxiliary_model.h"
#include "plugin/services/observability_services.h"

#include <nlohmann/json.hpp>

#include <condition_variable>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <stop_token>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <vector>

namespace dsh::plugin {

// 时间线定时阶段报告调度与汇总器：
// - 追踪顶层会话活跃区间、工具计数与近期进展证据
// - 按配置周期（默认 15m / 1h / 4h，最多 5 层）在后台线程池发起无工具 LLM 汇总并落盘为 plugin:timeline/report
// - 失败时发射 plugin:timeline/failure 供时间轴展示告警条，成功后自动清除；支持停用时安全排空
class TimelineReportScheduler : public std::enable_shared_from_this<TimelineReportScheduler> {
public:
  using EmitReportFn = std::function<void(std::string_view session_id, const nlohmann::json& report_payload)>;
  using EmitFailureFn = std::function<void(std::string_view session_id, std::string report_id, std::string message)>;
  using SnapshotFn = std::function<std::shared_ptr<const TimelineSnapshot>()>;

  TimelineReportScheduler(std::shared_ptr<llm::ProviderRegistry> providers,
                          std::shared_ptr<llm::AuxiliaryModelService> auxiliary_model,
                          std::weak_ptr<agent::SessionManager> session_mgr,
                          std::shared_ptr<compat::ConfigStore> config_store,
                          ThreadPool* pool,
                          std::stop_token ext_stop,
                          SnapshotFn snapshot_fn,
                          EmitReportFn emit_fn,
                          EmitFailureFn fail_fn = {});
  ~TimelineReportScheduler();

  void start();
  void shutdownAndDrain();

  void updateConfig(bool enabled,
                    std::string language,
                    std::string summary_prompt,
                    std::vector<int64_t> periods_ms,
                    std::vector<std::string> level_prompts = {});

  void recordModelSelection(std::string_view session_id, const llm::ModelSelection& sel);
  void onSessionEvent(std::string_view session_id, int delegation_depth, const compat::SessionEvent& ev);
  void onSessionDisposed(std::string_view session_id);

private:
  struct WorkRange {
    int64_t start_ms = 0;
    int64_t end_ms = 0;
  };

  struct SessionActivity {
    int64_t window_start_ms = 0;
    int64_t open_turn_ms = 0;
    int64_t last_activity_ms = 0;
    int64_t retry_after_ms = 0;
    int tool_count = 0;
    int total_tool_count = 0;  // 本次进程生命周期内新增工具调用次数
    int base_covered = 0;      // 冷重载后从历史报告最大 covered 水合的基准值
    bool covered_hydrated = false;
    bool inflight = false;
    llm::ModelSelection selection;
    std::vector<WorkRange> ranges;
    std::vector<std::string> recent_notes;
  };

  struct PendingJob {
    std::string session_id;
    int level = 0;
    int64_t start_ms = 0;
    int64_t end_ms = 0;
    int64_t period_ms = 0;
    int64_t work_ms = 0;
    int tool_count = 0;
    int covered = 0;
    std::string policy_json;  // 周期策略序列化结果：JSON.stringify([intervalMs, ...rollupFactors])
    llm::ModelSelection selection;
    std::string language;
    std::string summary_prompt;
    std::string level_prompt;
    std::string evidence_json;
    std::vector<std::string> child_ids;
  };

  void timerLoop();
  void pumpLocked(std::vector<PendingJob>& out_jobs);
  void dispatchJobs(std::vector<PendingJob>& jobs);
  bool executeJob(PendingJob job);
  Result<nlohmann::json> runLlmSummary(const PendingJob& job);

  std::shared_ptr<llm::ProviderRegistry> providers_;
  std::shared_ptr<llm::AuxiliaryModelService> auxiliary_model_;
  std::weak_ptr<agent::SessionManager> session_mgr_;
  std::shared_ptr<compat::ConfigStore> config_store_;
  ThreadPool* pool_ = nullptr;
  SnapshotFn snapshot_fn_;
  EmitReportFn emit_fn_;
  EmitFailureFn fail_fn_;

  std::stop_source stop_src_;

  mutable std::mutex mu_;
  std::condition_variable cv_;
  std::thread timer_thread_;
  bool started_ = false;
  bool shutting_down_ = false;
  size_t active_jobs_ = 0;

  bool enabled_ = true;
  std::string language_ = "ui";
  std::string summary_prompt_;
  std::vector<int64_t> periods_ms_ = {900000, 3600000, 14400000};
  std::vector<std::string> level_prompts_;
  std::unordered_map<std::string, SessionActivity> sessions_;
  // 必须位于成员列表末尾：确保最后构造、最先注销回调，避免回调访问已析构的锁/条件变量/线程
  std::stop_callback<std::function<void()>> ext_stop_cb_;
};

}  // namespace dsh::plugin
