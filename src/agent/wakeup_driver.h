#pragma once

#include "agent/agent_loop.h"
#include "agent/workspace/workspace_registry.h"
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

// 新建会话的投递目标：workspace_id 非空时归属该工作区并以其默认环境主目录为 cwd；
// workspace_id 为空时按 cwd 创建且不归入任何工作区，cwd 缺省沿用 Host 默认项目目录。
struct WakeupDestination {
  std::string workspace_id;
  std::optional<std::string> cwd;
  std::optional<std::string> agent_preset;
};

enum class TargetSessionCheck : uint8_t {
  Valid = 0,
  NotFound = 1,
  Subagent = 2,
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
      const WakeupDestination& destination,
      std::string session_title,
      std::string text,
      nlohmann::json source) = 0;

  // 当前宿主的工作区注册表；无头宿主未装配注册表时返回空
  virtual std::shared_ptr<WorkspaceRegistry> workspaceRegistry() const { return nullptr; }

  // 向已处于内存活跃态的会话静默注入上下文通知（不唤醒冷会话、不主动拉起新轮次）
  virtual void injectSessionNotice(std::string_view /*session_id*/,
                                   std::string /*text*/,
                                   nlohmann::json /*source*/) {}

  // 检查指定会话是否仍在执行或排队（用于定时任务执行槽位占位判断）
  virtual bool isSessionBusy(std::string_view /*session_id*/) const { return false; }

  // 恢复重启后仍滞留在目标会话收件箱中的定时任务投递；若该消息仍在排队或执行则返回 true
  virtual bool recoverOutstandingDelivery(std::string_view /*session_id*/,
                                          std::string_view /*message_id*/) {
    return false;
  }

  // 仅基于内存/磁盘头部信息校验目标会话存在性与子代理属性（不激活冷会话）
  virtual TargetSessionCheck checkTargetSession(std::string_view /*session_id*/) const {
    return TargetSessionCheck::Valid;
  }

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
