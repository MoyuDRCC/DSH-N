#pragma once

#include "agent/agent_hooks.h"
#include "agent/context_gov.h"
#include "agent/tool.h"
#include "base/event_bus.h"
#include "base/result.h"
#include "compat/attachments.h"
#include "compat/session_store.h"
#include "agent/execution_world.h"

#include <chrono>
#include <condition_variable>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace dsh::agent {

struct StreamUpdate;

// 共享单线程超时看门狗：统一管理所有并发工具调用的独立截止时间，空闲时 0% CPU 休眠
class ToolDeadlineWatchdog {
public:
  ToolDeadlineWatchdog() = default;
  ~ToolDeadlineWatchdog();

  uint64_t arm(std::chrono::steady_clock::time_point deadline,
               std::function<void()> on_timeout);
  void disarm(uint64_t ticket);
  void stop();

private:
  struct Entry {
    uint64_t ticket = 0;
    std::chrono::steady_clock::time_point deadline;
    std::function<void()> on_timeout;
  };

  void ensureStartedLocked();
  void loop();

  std::mutex mu_;
  std::condition_variable cv_;
  std::vector<Entry> entries_;
  uint64_t next_ticket_ = 1;
  std::thread worker_;
  bool started_ = false;
  bool stopping_ = false;
};

// 进程内全局共享超时看门狗实例（供批量工具与 PTC run_code 复用）
ToolDeadlineWatchdog& sharedToolDeadlineWatchdog();

// 全局默认单步并行工具调用上限（由内置 agent-loop 插件热更新，范围 1..32）
void setDefaultMaxParallelToolCalls(size_t limit) noexcept;
size_t defaultMaxParallelToolCalls() noexcept;

struct ExecHostCatalogEntry {
  std::string id;
  std::string display_name;
};

struct BatchExecutionEnv {
  SessionRef session;
  std::string preset = "standard";
  ToolExecutionMode execution_mode = ToolExecutionMode::Native;
  ScopedToolFilter tool_filter;
  int turn = 0;
  int step = 0;
  bool plan_entered = false;         // 当前会话是否曾进入过 Plan 模式（透传给 ToolActivationContext）
  bool is_direct_human_turn = true;  // 当前轮是否为顶级直接人类轮次（供 Goal 权威校验）
  int consecutive_goal_rounds = 0;   // 当前目标连续自主推进轮数（供 Goal blocked 阈值校验）
  bool model_supports_images = false;
  bool team_mode = false;
  std::unordered_set<std::string> loaded_skills;
  std::unordered_set<std::string> loaded_mcp_tools;
  SandboxMode sandbox_mode = SandboxMode::WorkspaceWrite;
  std::string approval_policy = "on-request";
  bool auto_session = false;  // 会话权限预设为 auto（含委派子代理 pin_approval_never 场景）
  bool pin_approval_never = false;  // 子代理或无头后台显式锁死零弹窗审批
  std::filesystem::path dsh_home;
  size_t max_parallel = defaultMaxParallelToolCalls();
  ContextGovConfig context_gov;
  std::stop_token turn_stop;
  std::stop_token steer_stop;
  // PTC 常驻环境 owner（Agent 身份 token）与本次 run_code 外层是否已获批提权（临时环境 + 子调用继承）
  std::string ptc_state_owner;
  bool ptc_escalated = false;
  // Auto 权限模式外层回复批已整批审查放行：内部 PTC 子调用不再审查、不再逐调用弹人工审批
  bool auto_reviewed = false;

  ToolRegistry* tools = nullptr;
  IPtcRuntime* ptc_runtime = nullptr;
  EventBus* bus = nullptr;
  std::shared_ptr<compat::AttachmentStore> attachments;
  RepeatToolReminder* repeat_reminder = nullptr;
  IUserInteractionGate* interaction = nullptr;

  std::function<bool(const ToolPreExecuteContext&, std::string& deny_reason)> approval_cb;
  std::function<std::shared_ptr<IExecutionWorld>()> resolve_world;
  // 按指定主机解析独立执行世界（host_id 为空=本地机器；host_cwd 为该主机绝对目录），不改变会话绑定。
  std::function<std::shared_ptr<IExecutionWorld>(std::optional<std::string_view> host_id,
                                                 std::string_view host_cwd)> resolve_host_world;
  // 绑定指定主机世界为会话当前执行世界（不释放当前 PTC owner、不写事件；事件由 change_host 写入）。
  std::function<Result<std::shared_ptr<IExecutionWorld>>(std::optional<std::string_view> host_id,
                                                         std::string_view host_cwd)> bind_host_world;
  // 读取当前会话事件快照（供 change_host/list_host 折叠 allowed 与各主机目录）；为空时回退默认 local。
  std::function<std::vector<compat::SessionEvent>()> read_session_events;
  // 已注册执行主机目录（供 list_host 过滤与别名冲突检查）；为空时以 allowed 列表项作为候选。
  std::function<std::vector<ExecHostCatalogEntry>()> host_catalog;
  // 当前执行世界主机（nullopt=本地）不允许时返回 rc.1 拒绝文本；为空表示未启用门禁。
  std::function<std::optional<std::string>(std::optional<std::string_view>)> host_denial;
  std::function<Result<compat::SessionSeq>(compat::SessionEvent)> append_event;
  std::function<void(const StreamUpdate&)> emit_stream;
};

struct BatchExecutionOutcome {
  bool aborted = false;
  bool conclude_turn = false;
  std::optional<bool> next_plan_mode;           // 批内工具产生的延迟 Plan 模式意图（在下一步 pre-step 提交）
  std::vector<llm::Message> deferred_messages;  // 交由 AgentLoop 压入 next-step 收件箱走下一步 pre-step 管线
};

struct SubCallWaveItem {
  std::string sub_call_id;
  std::string tool_name;
  nlohmann::json args = nlohmann::json::object();
};

// 受控嵌套子调用波次执行器（供 PTC 程序内单次或批量并发调用与 Workflow 复用完整预检、审批与并发池管线）
std::vector<ToolResult> executeGuardedSubCallWave(
    const std::string& root_call_id,
    const std::vector<SubCallWaveItem>& items,
    const BatchExecutionEnv& env,
    std::stop_token run_stop,
    std::string_view caller_label = "run_code",
    std::optional<std::chrono::steady_clock::time_point> parent_deadline = std::nullopt);

// 保序并发工具批次执行器：
// - 连续满足 isConcurrencySafe(args) 的只读调用合入并发波次（上限 max_parallel=8）
// - 写操作与交互独占工具作为同步屏障波次单独执行
// - 无论波次内完成先后，所有 tool/call、tool/result 与尾部 deferred_messages 严格按模型调用顺序确定性落盘
Result<BatchExecutionOutcome> executeToolBatch(
    const std::vector<llm::ContentBlock>& tool_calls,
    const BatchExecutionEnv& env);

}  // namespace dsh::agent
