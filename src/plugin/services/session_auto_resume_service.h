#pragma once

#include <cstdint>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

namespace dsh::plugin {

struct AutoResumePendingItem {
  std::string session_id;
  std::string title;
};

struct AutoResumeReportItem {
  std::string session_id;
  std::string title;
  bool resumed = false;
  std::string error;
  std::string error_code;  // 保留原版 tables.runs.items[].errorCode（如 SESSION_AUTO_RESUME_UNFLUSHED）
};

struct AutoResumeSnapshot {
  bool enabled = false;
  bool crash_loop_guarded = false;
  std::vector<AutoResumePendingItem> awaiting_decision;
  std::vector<AutoResumeReportItem> last_report;
  int64_t last_report_ms = 0;
};

// 会话自动续跑服务契约：协调正常重启后的自动续跑、短时反复崩溃保护的确认卡片及恢复结果报告
class SessionAutoResumeService {
public:
  virtual ~SessionAutoResumeService() = default;

  virtual AutoResumeSnapshot snapshot() const = 0;
  virtual void setUiNotify(std::function<void()> notify) = 0;
  // 进程正常优雅退出时调用，显式标记 settled=true 避免短时正常使用被误判为崩溃循环
  virtual void markGracefulShutdown() = 0;

  virtual void resumeSession(std::string_view session_id) = 0;
  virtual void resumeAllPending() = 0;
  virtual void dismissPending(std::string_view session_id) = 0;
  virtual void dismissAllPending() = 0;
  virtual void dismissReport() = 0;
};

}  // namespace dsh::plugin
