#pragma once

#include "agent/agent_loop.h"
#include "base/result.h"

#include <nlohmann/json.hpp>

#include <optional>
#include <string>
#include <string_view>

namespace dsh::agent {

struct WakeupDeliveryOutcome {
  std::string session_id;
  std::string message_id;
};

// 统一跨会话异步唤醒驱动接口（解耦 ScheduleService、AsyncAgentRegistry、BackgroundJobManager 与 SessionManager）
class ISessionWakeupDriver {
public:
  virtual ~ISessionWakeupDriver() = default;

  // 唤醒已有会话（若当前处于冷态则自动挂载写句柄），投递消息并在后台驱动 runPendingTurns
  virtual Result<WakeupDeliveryOutcome> wakeSession(
      std::string_view session_id,
      std::string text,
      nlohmann::json source,
      InboxTarget target = InboxTarget::NextTurn) = 0;

  // 创建或复用保留会话（供 Schedule target == new_once / new 使用），投递消息并驱动运行
  virtual Result<WakeupDeliveryOutcome> wakeOrCreateSession(
      std::string_view reserved_session_id,
      const std::optional<std::string>& cwd,
      const std::optional<std::string>& agent_preset,
      std::string session_title,
      std::string text,
      nlohmann::json source) = 0;

  // 后台 Shell/SSH 作业退出唤醒（含 <=2048B 输出内联与单会话连续 8 次熔断）
  virtual void notifyBackgroundJobExited(
      std::string_view session_id,
      std::string_view job_id,
      int exit_code,
      std::string_view description,
      std::string_view combined_output) = 0;

  // 模型显式调用 job_output 读取已结束作业时撤回尚未认领的完成通知
  virtual void onJobOutputRead(std::string_view session_id,
                               std::string_view job_id,
                               bool job_settled) = 0;
};

}  // namespace dsh::agent
