#pragma once

#include "agent/agent_hooks.h"
#include "agent/agent_inbox.h"
#include "agent/context_gov.h"
#include "agent/goal_state.h"
#include "agent/tool.h"
#include "base/event_bus.h"
#include "base/result.h"
#include "base/thread_pool.h"
#include "compat/attachments.h"
#include "compat/session_store.h"
#include "agent/execution_world.h"
#include "llm/provider.h"

#include <atomic>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <shared_mutex>
#include <stop_token>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace dsh::agent {

struct ResolvedSessionPreset;
struct SystemPromptAssemblyInput;
struct PromptLiveSettings;
class RequestHeaderTracker;
class WorkspaceRegistry;
class SessionManager;

enum class AgentStatus : uint8_t { Idle, Running, Maintenance };
enum class InboxTarget : uint8_t { NextTurn, Steering, Inject };

struct AgentCancelCause {
  enum class Kind : uint8_t { User, Parent, Hook, Disposed };
  Kind kind = Kind::User;
  std::string reason;
};

// 收件箱中待执行排队项的轻量附件元数据（供 QueueDock 与 PendingSteeringBubble 跨会话回显）
struct PendingInboxAttachment {
  bool is_image = false;
  std::string attachment_id;
  std::string name;
  int64_t bytes = 0;
  int width = 0;
  int height = 0;
};

// 收件箱中待执行的排队项轻量快照（供 UI 切换会话与侧边栏回填 QueueDock）
struct PendingInboxItem {
  std::string id;
  std::string text;
  bool steering = false;
  bool has_non_text = false;
  std::vector<PendingInboxAttachment> attachments;
};

// 实时流式推送给 UI / CLI 的轻量不可变通知帧
struct StreamUpdate {
  enum class Kind : uint8_t {
    StatusChanged,
    EventAppended,
    TextDelta,
    ReasoningDelta,
    ToolCallStarted,
    ToolCallFinished,
    TurnEnded,
    ErrorRaised,
  };
  Kind kind = Kind::TextDelta;
  std::string session_id;
  int turn = 0;
  int step = 0;
  AgentStatus status = AgentStatus::Idle;
  std::string text;
  std::string call_id;
  std::string tool_name;
  bool is_error = false;
  std::optional<compat::SessionEvent> event;
  std::optional<Error> error;
};

using StreamListener = std::function<void(const StreamUpdate&)>;

// 审批回调（返回 true 允许，false 拒绝并附理由）
using ApprovalCallback = std::function<bool(const ToolPreExecuteContext&, std::string& deny_reason)>;

// 按会话标识与工作区动态解析隔离执行世界的回调
using SessionWorldResolver =
    std::function<std::shared_ptr<IExecutionWorld>(std::string_view session_id, std::string_view workspace_root)>;

struct AgentOptions {
  llm::ModelSelection selection;
  std::string system_prompt;        // 为空时自动采用 AgentPresetRegistry 中对应预设的人设模板（含 {{model}} 替换）
  std::string preset = "standard";  // "standard" | "chat" | "cordis" | "ptc" | "minimal" | 自定义预设 ID
  std::string workspace_root;
  std::string creator_workspace_id;  // 创建该会话的 UI 工作区归属（不参与执行 cwd；后台创建留空）
  std::string subagent_role;        // 子智能体委派角色（注入 runtime-context 而非 system_prompt，保持前缀缓存一致）
  std::string ui_locale = "zh-CN";  // 界面语言（供 chat 预设 latest-reminder 8 语种日期行生成）
  int max_steps_per_turn = 0;       // 0 表示不设硬步数上限；正整数表示显式上限
  bool plan_mode = false;
  bool session_log_upload_enabled = false;
  bool disable_progress_updates = false;
  bool include_harness_identity = true;  // 无实时快照时的静态回退值
  bool include_runtime_context = true;
  std::shared_ptr<PromptLiveSettings> prompt_live_settings;  // 每步读取的实时提示开关
  bool memory_compacted = false;
  uint64_t inherited_event_count = 0;
  std::optional<compat::SessionSeq> pre_pruned_below_seq;
  SandboxMode sandbox_mode = SandboxMode::WorkspaceWrite;
  std::string approval_policy = "on-request";
  bool pin_approval_never = false;  // 子代理或无头后台显式锁死审批为 never（与主会话完全权限档位解耦）
  std::string permission_preset;  // "read-only" | "workspace-write" | "danger-full-access" | "auto"（空则由 sandbox/policy 推导）
  ContextGovConfig context_gov;
  ScopedToolFilter tool_filter;
  IUserInteractionGate* interaction_gate = nullptr;
  std::shared_ptr<IExecutionWorld> world;
  SessionWorldResolver world_resolver;
  // worktree 只读查询：由 SessionManager 注入、worktree 插件注册；切到执行主机前要求当前目录不在记录 worktree 内。
  std::function<std::optional<std::string>(std::string_view session_id)> active_worktree_of_session;
  std::shared_ptr<WorkspaceRegistry> workspace_registry;  // 会话环境跟随来源；无注册表时旧日志保持无环境
  // 子代理无环境记录时，首步 live 查活跃创建者的日志/当前环境；不保存创建时冻结快照。
  std::weak_ptr<SessionManager> creator_session_manager;
  std::string creator_session_id;
};

// 手动压缩参数（解耦聚焦指令、命令审计 ID 与静态覆盖摘要）
struct CompactOptions {
  std::string focus_instructions;
  std::optional<std::string> source_command_id;
  std::string static_summary_override;
};

class AgentLoop {
public:
  AgentLoop(compat::SessionWriteHandle write_handle,
            std::vector<compat::SessionEvent> initial_events,
            std::shared_ptr<llm::ProviderRegistry> providers,
            std::shared_ptr<ToolRegistry> tools,
            std::shared_ptr<compat::AttachmentStore> attachments,
            std::shared_ptr<EventBus> bus,
            AgentOptions options);
  ~AgentLoop();

  const std::string& sessionId() const noexcept { return write_handle_.header().id; }
  const compat::SessionHeader& sessionHeader() const noexcept { return write_handle_.header(); }
  const std::filesystem::path& logPath() const noexcept { return write_handle_.logPath(); }
  bool writeHandleValid() const noexcept { return write_handle_.valid(); }
  AgentStatus status() const noexcept { return status_.load(std::memory_order_seq_cst); }
  bool planMode() const noexcept { return plan_mode_.load(std::memory_order_acquire); }
  bool planEntered() const noexcept { return plan_entered_.load(std::memory_order_acquire); }
  bool isDirectHumanTurn() const noexcept { return is_direct_human_turn_.load(std::memory_order_acquire); }
  int consecutiveGoalRounds() const noexcept { return consecutive_goal_rounds_.load(std::memory_order_acquire); }
  SandboxMode sandboxMode() const noexcept;
  std::string approvalPolicy() const;
  std::string permissionPreset() const;
  // 日志当前跟随的环境 id（最新 environment/change）；无记录返回空。
  std::string currentEnvironmentId() const;

  void setPlanMode(bool enabled);
  void setSessionLogUploadEnabled(bool enabled);
  void setSandboxMode(SandboxMode mode);
  void setApprovalPolicy(std::string policy);
  void setPermissionPreset(std::string preset, bool force_persist = false);
  void setPreset(std::string preset);
  // 切换尚未锁定预设会话的活动预设，并按 V4 规范追加 agent-preset/selected（绝不改写首行 SessionHeader）
  Result<bool> selectPresetForSession(std::string preset);
  void setInteractionGate(IUserInteractionGate* gate);
  void setModelSelection(const llm::ModelSelection& sel);
  // 切换工作目录/执行主机：先按 allowed hosts 与 worktree 记录校验，失败不改变状态且不写事件。
  Result<void> setWorkspaceRoot(std::string workspace_root);
  // 当前会话执行主机（nullopt=本地）不在 allowed hosts 时返回 rc.1 拒绝文本；允许时返回 nullopt。
  std::optional<std::string> execHostDenial(std::optional<std::string_view> host_id) const;
  void setListener(StreamListener listener);
  uint64_t subscribeStream(StreamListener listener);
  void unsubscribeStream(uint64_t sub_id);
  void setApprovalCallback(ApprovalCallback cb);
  ApprovalCallback approvalCallback() const;

  // 向当前会话写入插件命名空间事件（强制 "plugin:<plugin_id>/<name>" 与 ignorable: true）
  Result<void> appendPluginEvent(std::string_view plugin_id,
                                 std::string_view event_name,
                                 nlohmann::json data);
  Result<compat::SessionSeq> appendPluginEventWithSeq(std::string_view plugin_id,
                                                      std::string_view event_name,
                                                      nlohmann::json data);

  // 向当前会话写入已知非 Surface 领域事件（如 team/mode、team/task、subagent/spawn、subagent/end、action-cards/decision）
  Result<void> appendDomainEvent(std::string_view event_type, nlohmann::json data);
  Result<compat::SessionSeq> appendDomainEventWithSeq(std::string_view event_type, nlohmann::json data);
  Result<void> appendTeamEvent(std::string_view event_type, nlohmann::json data);

  // 更新会话标题事件（严格遵循 V4 messageSeqs 约束）
  Result<void> updateSessionTitle(std::string title, std::string_view source_kind = "plugin");

  // 写入或删除消息点赞/点踩反馈事件（支持携带问题分类与补充说明）
  Result<void> recordMessageFeedback(std::string message_id,
                                     int rating,
                                     std::vector<std::string> categories = {},
                                     std::string note = {});

  // 投递用户输入（NextTurn 排队 / Steering 下一步引导 / Inject 合成上下文；返回分配的 message_id）
  std::string enqueueMessage(std::string text,
                             InboxTarget target = InboxTarget::NextTurn,
                             std::vector<llm::ContentBlock> extra_blocks = {});
  std::string enqueueMessageWithSource(std::string text,
                                       nlohmann::json source,
                                       InboxTarget target = InboxTarget::NextTurn,
                                       std::vector<llm::ContentBlock> extra_blocks = {});

  // 按 message_id 撤回、原位编辑或原子转为插话尚未被认领的排队消息，并写入 agent/inbox/spliced 审计事件
  Result<bool> removeQueuedMessage(std::string_view message_id);
  Result<bool> replaceQueuedMessage(std::string_view message_id,
                                    std::string new_text,
                                    std::vector<llm::ContentBlock> extra_blocks = {});
  Result<bool> steerQueuedMessage(std::string_view message_id);
  bool hasPendingTurnWork() const;
  // 判断循环是否真正处于活跃执行态（运行/维护中，或未取消且仍有待自动续跑的排队轮次）
  bool isActivelyRunning() const;
  // 读取当前收件箱中尚未被认领的用户排队项与插话项快照
  std::vector<PendingInboxItem> pendingInboxSnapshot() const;
  // 订阅收件箱新输入信号（不消费队列），供 wait_agent 等待下一步输入时被跨线程唤醒
  uint64_t subscribeInboxSignal(std::function<void()> listener);
  void unsubscribeInboxSignal(uint64_t id);
  // 当前下一步（next-step）待认领输入的 message id，wait_agent 用于判断是否有尚未报告的新输入
  std::vector<std::string> pendingNextStepMessageIds() const;

  // 驱动所有待执行的排队轮次（每轮认领至多 1 条 NextTurn 提问与全部待注入 NextStep 项）
  Result<void> runPendingTurns(std::stop_token external_stop = {});
  // 显式唤醒：不插入新消息，请求驱动当前 Agent 已有的待处理收件箱；在 maintenance/正在 abort 的
  // turn 之后锁存，等 Agent 收敛到 idle 后消费。空收件箱或已 dispose 时为 no-op。
  void wake() noexcept;
  // 本 Agent 常驻 PTC 环境的 owner token（用于进程内 QuickJS 环境归属与释放）
  const std::string& ptcStateOwner() const noexcept { return ptc_state_owner_; }

  // 显式手动 /compact 压缩历史（Maintenance 阶段；支持 stop_token 与 cancel() 实时中断）
  Result<void> compactHistory(std::string_view summary_markdown = "", std::stop_token external_stop = {});
  // 返回 true 表示实际产生了压缩事件，false 表示当前无可压缩区间
  Result<bool> compactHistoryWithOptions(const CompactOptions& opts, std::stop_token external_stop = {});

  // 取消当前正在运行的 Turn（记录精确原因并保留已流式输出的可见前缀；默认清空排队收件箱，keep_inbox=true 时保留）
  void cancel(AgentCancelCause cause = {AgentCancelCause::Kind::User, {}}, bool keep_inbox = false);
  bool wasLastTurnCancelled() const noexcept { return last_turn_cancelled_.load(std::memory_order_acquire); }

  // 控制当前进程生命周期内 Goal 自动推进是否武装（冷重载/错误/中断后自动解除，防止旧会话意外自启）
  void setGoalArmed(bool armed) noexcept { goal_armed_.store(armed, std::memory_order_release); }
  bool isGoalArmed() const noexcept { return goal_armed_.load(std::memory_order_acquire); }
  bool hasRunningBackgroundSubagents() const;

  // 原子化串行执行 Goal 变更（支持同批写入 goal/change 及伴随 plugin:dsh-native/goal-criteria）
  Result<bool> mutateGoalEvent(
      const std::function<std::optional<std::pair<int64_t, nlohmann::json>>(
          const std::optional<GoalRecord>& cur)>& builder);
  Result<bool> mutateGoalEventBatch(
      const std::function<std::vector<compat::SessionEvent>(const std::optional<GoalRecord>& cur)>& builder);

  // 严格获取完整事件快照；若已裁剪区间的磁盘回读或内存压缩正文还原失败，返回明确错误，绝不静默返回残缺历史
  Result<std::vector<compat::SessionEvent>> tryEventsSnapshot() const;
  Result<std::vector<compat::SessionEvent>> tryEventsSnapshotFromSeq(compat::SessionSeq min_seq) const;
  // 便捷快照接口（内部委托 tryEventsSnapshotFromSeq，失败时返回空向量而不返回裁剪后的残缺历史）
  std::vector<compat::SessionEvent> eventsSnapshot() const;
  // 零拷贝直接投影当前活跃模型上下文，避免为读取最终消息而整表拷贝历史事件
  std::vector<llm::Message> deriveMessagesSnapshot() const;
  // 零拷贝只读访问内存事件表（持共享叶锁，回调内仅允许纯内存只读操作，严禁回调 AgentLoop 写锁或做 IO）
  template <typename Fn>
  decltype(auto) withEventsRead(Fn&& fn) const {
    std::shared_lock<std::shared_mutex> lk(events_mu_);
    return fn(events_);
  }
  bool hasPrunedHistoryAt(compat::SessionSeq seq) const noexcept {
    return events_pruned_.load(std::memory_order_acquire) &&
           seq <= pruned_below_seq_.load(std::memory_order_acquire);
  }
  size_t eventCount() const noexcept;
  compat::SessionSeq nextSeq() const noexcept;
  // 仅拷贝 seq >= min_seq 的尾部增量事件（内部委托 tryEventsSnapshotFromSeq，失败时返回空向量）
  std::vector<compat::SessionEvent> eventsSnapshotFromSeq(compat::SessionSeq min_seq) const;
  SessionRef makeSessionRef() const;
  AgentOptions options() const;
  struct CompactionTxHooks;

private:
  struct StepLlmOutcome;
  struct StepRuntimeBundle {
    int turn = 0;
    int step = 0;
    int64_t ctx_win = 0;
    int64_t compact_trigger = 0;
    const AgentOptions& opts;
    const ResolvedSessionPreset& preset;
    const SessionBootstrapContext& boot;
    const std::filesystem::path& dsh_home;
    const std::optional<std::filesystem::path>& ws_opt;
    const std::vector<compat::SkillDescriptor>& all_skills;
    const SystemPromptAssemblyInput& sp_in;
    const StepPrepareContext& step_ctx;
    RequestHeaderTracker& header_tracker;
    bool& boot_extra_emitted;
  };
  struct CompactionPassReport {
    bool committed = false;
    bool failed = false;
    std::string error_code;
    std::string error_message;
  };

  void appendApprovalPolicyChangeNotice(std::vector<compat::SessionEvent>& batch,
                                        std::string_view prev_policy,
                                        std::string_view next_policy,
                                        int64_t ts,
                                        bool& defer_notice_to_next_step);
  Result<void> appendEvent(compat::SessionEvent ev);
  Result<std::vector<compat::SessionSeq>> appendEventBatch(std::vector<compat::SessionEvent> batch);
  Result<std::vector<compat::SessionSeq>> appendEventBatchIf(
      std::vector<compat::SessionEvent> batch,
      const std::function<Result<void>(const std::vector<compat::SessionEvent>&)>& precondition);
  void flushPendingPlanIntentIfSafe();
  CompactionTxHooks makeCompactionTxHooks();
  void emit(StreamUpdate upd);
  void setStatus(AgentStatus next);
  void nudgeInboxSignals();
  Result<void> recoverOrphanedTurnIfNeeded();
  // 归还本进程已认领但尚未随 step/start 提交的收件箱消息（returnClaims）
  Result<void> returnPendingInboxClaims();
  // 将中断轮次遗留的未打开 step claim 恢复到 next-turn 队首（restoreInterrupted）
  Result<void> restoreInterruptedInboxClaims();
  // 统一执行一次流式 LLM 压缩事务：先落盘 compaction/start，流式完成后落盘摘要与 compaction/end（失败则落盘带错 end）
  Result<bool> executeLlmCompactionTransaction(const CompactionRunOptions& run_options,
                                               const llm::ModelSelection& comp_sel,
                                               const std::vector<llm::ToolSchema>& comp_tools,
                                               std::optional<int> open_turn,
                                               int64_t summary_max_tokens,
                                               std::stop_token stop);
  Result<bool> runCompactionPass(const StepRuntimeBundle& ctx,
                                 const CompactionRunOptions& run_options,
                                 const llm::ModelSelection& comp_sel,
                                 const std::vector<llm::ToolSchema>& comp_tools,
                                 bool reconcile_after,
                                 std::stop_token turn_stop,
                                 CompactionPassReport* report = nullptr);
  Result<void> reconcileStepRequestHeader(const StepRuntimeBundle& ctx);
  Result<StepLlmOutcome> executeStepLlmWithRetry(const StepRuntimeBundle& ctx,
                                                 const std::shared_ptr<llm::ILlmProvider>& provider,
                                                 std::stop_token turn_stop);
  Result<bool> runSingleTurn(std::vector<llm::Message> claimed_inputs,
                             std::vector<compat::SessionEvent> claim_splices,
                             std::stop_token turn_stop);

  compat::SessionWriteHandle write_handle_;
  std::shared_ptr<llm::ProviderRegistry> providers_;
  std::shared_ptr<ToolRegistry> tools_;
  std::shared_ptr<compat::AttachmentStore> attachments_;
  std::shared_ptr<EventBus> bus_;
  AgentOptions options_;

  mutable std::mutex run_turn_mu_;
  mutable std::mutex goal_mu_;   // 串行保护 Goal 读写与续跑判定（锁序：goal_mu_ -> write_mu_ / mu_ / events_mu_ / cancel_mu_）
  mutable std::mutex write_mu_;  // 串行保护磁盘追加与内存 events_ 追加同序（锁序：write_mu_ -> events_mu_，绝不嵌套 mu_）
  mutable std::mutex mu_;
  mutable std::shared_mutex events_mu_;  // 叶锁：仅保护 events_，持锁期间禁止再获取 mu_ / write_mu_ 或执行外部回调
  std::vector<compat::SessionEvent> events_;
  compat::SessionSeq initial_next_seq_ = 0;
  bool events_compacted_ = false;
  std::atomic<bool> events_pruned_{false};
  std::atomic<compat::SessionSeq> pruned_below_seq_{0};
  std::atomic<int> overflow_recoveries_{0};
  std::string pressure_failure_target_;
  int64_t pressure_failure_count_ = 0;
  std::unordered_set<std::string> warned_pressure_config_targets_;
  bool resumed_header_pending_ = false;
  // 请求头 series 归属状态：requestHeaderLogged / requestSurfaceGeneration
  bool request_header_logged_ = false;
  uint64_t request_surface_generation_ = 0;
  // 表面内容代次：每次提交有效 SurfaceReplace 或命中活跃节点的 image/offload 推进一代
  std::atomic<uint64_t> surface_content_generation_{0};
  AgentInbox inbox_;
  StreamListener listener_;
  uint64_t next_stream_sub_id_ = 1;
  std::vector<std::pair<uint64_t, StreamListener>> stream_subscribers_;
  mutable std::mutex inbox_signal_mu_;
  std::unordered_map<uint64_t, std::function<void()>> inbox_signal_listeners_;
  uint64_t next_inbox_signal_id_ = 1;
  ApprovalCallback approval_cb_;
  RepeatToolReminder repeat_reminder_;

  std::atomic<AgentStatus> status_{AgentStatus::Idle};
  std::atomic<bool> plan_mode_{false};
  std::atomic<bool> plan_entered_{false};
  std::atomic<bool> is_direct_human_turn_{true};
  std::atomic<int> consecutive_goal_rounds_{0};
  std::optional<std::pair<bool, bool>> pending_plan_intent_;  // {active, narrate}，运行中延迟至下一步 pre-step 提交
  std::atomic<bool> goal_armed_{false};
  std::atomic<bool> last_turn_cancelled_{false};
  std::atomic<bool> wake_latched_{false};  // 显式 wake() 锁存，runPendingTurns 入口消费以越过取消冻结
  std::string ptc_state_owner_;            // PTC 常驻环境 owner token（构造时生成，随 Agent 生命周期）
  int last_turn_ = 0;

  std::mutex cancel_mu_;
  std::stop_source turn_stop_src_;
  std::stop_source step_steer_src_;
  AgentCancelCause cancel_cause_{AgentCancelCause::Kind::User, {}};
};

// 判断当前选定模型是否支持多模态图像输入块
bool modelSupportsImages(const std::shared_ptr<llm::ProviderRegistry>& providers,
                         const llm::ModelSelection& sel);

// 内存中精简已完成 assistant/message 的冗余 stream 逐块数组（磁盘日志原样保留），同时无损提取 usage/firstTokenMs；返回是否实际发生裁剪
bool compactEventForMemory(compat::SessionEvent& ev, bool keep_stream);

// 判断事件是否为仅用于 UI/审计的纯遥测事件（AgentLoop 内核逻辑永不读取，历史冷挂载时无需常驻内存）
bool isNonKernelTelemetryEvent(std::string_view type) noexcept;

}  // namespace dsh::agent
