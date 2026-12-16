#pragma once

#include <cstdint>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

namespace dsh::plugin {

enum class AutoResumeItemStatus : uint8_t {
  AwaitingDecision,
  Queued,
  Resuming,
  Resumed,
  Failed,
};

struct AutoResumePendingItem {
  std::string session_id;
  std::string title;
};

struct AutoResumeProgressItem {
  std::string session_id;
  std::string title;
  AutoResumeItemStatus status = AutoResumeItemStatus::Queued;
  std::string error;
  std::string error_code;  // 精准错误码（如 session/agent-busy、session/writer-held、session/not-found、SESSION_AUTO_RESUME_UNFLUSHED）
};

struct AutoResumeReportItem {
  std::string session_id;
  std::string title;
  bool resumed = false;
  std::string error;
  std::string error_code;
};

struct AutoResumeEarlierRun {
  std::string run_id;
  int64_t started_at_ms = 0;
  std::vector<AutoResumeReportItem> items;
};

struct AutoResumeSnapshot {
  bool enabled = false;
  bool previous_run_settled = true;
  bool crash_loop_guarded = false;
  int selection_limit = 10;
  std::vector<AutoResumePendingItem> awaiting_decision;
  std::vector<AutoResumeProgressItem> progress_items;
  std::vector<AutoResumeReportItem> last_report;
  int64_t last_report_ms = 0;
  std::vector<AutoResumeEarlierRun> earlier_runs;
};

// 会话自动续跑服务契约：协调重启后的自动续跑、短时退出保护的确认浮卡与并发恢复进度/结果报告
class SessionAutoResumeService {
public:
  virtual ~SessionAutoResumeService() = default;

  virtual AutoResumeSnapshot snapshot() const = 0;
  virtual void setUiNotify(std::function<void()> notify) = 0;

  virtual void resumeSession(std::string_view session_id) = 0;
  virtual void resumeSelected(const std::vector<std::string>& session_ids) = 0;
  virtual void resumeAllPending() = 0;
  virtual void dismissPending(std::string_view session_id) = 0;
  virtual void dismissAllPending() = 0;
  virtual void dismissReport() = 0;
  virtual void acknowledgeEarlierRun(std::string_view run_id) = 0;
};

}  // namespace dsh::plugin
