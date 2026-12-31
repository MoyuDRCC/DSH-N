#include "agent/tool_batch.h"
#include "agent/tool_batch_auto_review.h"

#include "agent/agent_loop.h"
#include "agent/ptc_executor.h"
#include "base/crypto.h"
#include "base/thread_pool.h"
#include "base/time_utils.h"
#include "base/utf.h"
#include "compat/session_types.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <condition_variable>

namespace dsh::agent {

namespace {

std::atomic<size_t> g_default_max_parallel_tool_calls{10};

int64_t nowMs() { return nowEpochMs(); }

bool canEmitCustomSessionEvent(std::string_view ev_type) noexcept {
  if (compat::isSurfaceEventType(ev_type)) return false;
  return compat::isCanonicalPluginRecordType(ev_type) || compat::isKnownSessionEventType(ev_type);
}

std::string jsonStrOr(const nlohmann::json& j, const char* k, std::string_view fallback = {}) {
  if (!j.is_object()) return std::string(fallback);
  auto it = j.find(k);
  return (it != j.end() && it->is_string()) ? it->get<std::string>() : std::string(fallback);
}

// 独立于会话执行世界门禁的工具：ssh_* 跨机工具（D3）、list_host（independent）、change_host（explicit）。
// 执行世界主机门禁：目标执行世界主机不在 allowed hosts 时拒绝。
bool isIndependentOfSessionHost(std::string_view tool_name) {
  return tool_name.starts_with("ssh_") || tool_name == "list_host" || tool_name == "change_host";
}

std::shared_ptr<IExecutionWorld> resolveCallWorld(const BatchExecutionEnv& env, std::string_view tool_name) {
  if (isIndependentOfSessionHost(tool_name)) return nullptr;
  return env.resolve_world ? env.resolve_world() : nullptr;
}

std::optional<std::string> execHostDenialFor(const BatchExecutionEnv& env, const ToolPreExecuteContext& pre,
                                             const std::shared_ptr<IExecutionWorld>& target_world) {
  if (!env.host_denial || isIndependentOfSessionHost(pre.tool_name)) return std::nullopt;
  const std::string host_id = target_world ? target_world->executionHostId() : std::string{};
  std::optional<std::string_view> host =
      host_id.empty() ? std::nullopt : std::optional<std::string_view>(host_id);
  return env.host_denial(host);
}

void recordExecHostDenial(ToolPreExecuteContext& pre, std::string message) {
  pre.error_name = "HostNotAllowedError";
  pre.error_code = "HOST_NOT_ALLOWED";
  pre.propose(ApprovalDecision::Deny, message);
}

// 判断在当前沙箱与审批策略下，未被前置钩子裁决（Undecided）的变更工具是否由沙箱直接执行而无需人工弹窗
bool isWorkspaceWriteAutoAllowed(const ToolPreExecuteContext& pre, const BatchExecutionEnv& env,
                                 SandboxMode effective_mode) {
  // untrusted 以及 auto（未由批级自动审查放行时）均不自动放行变更工具，严格 fail-closed 走人工审批
  if (env.approval_policy == "untrusted" || env.approval_policy == "auto" || env.auto_session) return false;
  if (effective_mode == SandboxMode::DangerFullAccess) {
    return true;
  }
  if (isStrictlyWiderSandboxRequest(jsonStrOr(pre.parsed_args, "sandbox_permissions"), effective_mode)) {
    return false;
  }

  // 会话内部编排/计划/目标/定时/作业控制工具仅操作当前会话状态，无需沙箱人工审批弹窗
  if (pre.tool_name == "todo_write" || pre.tool_name == "change_host" ||
      pre.tool_name == "create_goal" || pre.tool_name == "update_goal" ||
      pre.tool_name == "job_kill" || pre.tool_name == "interrupt_agent" ||
      pre.tool_name.starts_with("timeline_") || pre.tool_name.starts_with("team_task_") ||
      pre.tool_name.starts_with("schedule_") || pre.tool_name.starts_with("terminal_")) {
    return true;
  }

  // 文件写/改工具由 LocalWorld 严格执行 ReadOnly/WorkspaceWrite 边界与只读拒绝（未提权时直接返回沙箱拒绝提示，不弹无效审批框）
  if (pre.tool_name == "str_replace_editor" && jsonStrOr(pre.parsed_args, "command") == "view") {
    return true;
  }
  if (pre.tool_name == "write" || pre.tool_name == "write_file" ||
      pre.tool_name == "edit" || pre.tool_name == "edit_file" ||
      pre.tool_name == "apply_patch" || pre.tool_name == "str_replace_editor") {
    return true;
  }

  // 常规 Shell 命令由 OS 沙箱直接隔离执行（ReadOnly/WorkspaceWrite 均不弹窗，仅显式提权或高危拦截才审批）
  if (pre.tool_name == "bash" || pre.tool_name == "pwsh" || pre.tool_name == "shell" ||
      pre.tool_name == "run_shell" || pre.tool_name == "run_command" ||
      pre.tool_name == "exec" || pre.tool_name == "execute_command") {
    return true;
  }
  return false;
}

// 标准模式与 PTC 嵌套子调用共用的人工审批门控判定，消除双路径漂移
bool needsHumanApproval(const ToolPreExecuteContext& pre, const BatchExecutionEnv& env,
                        SandboxMode effective_mode) {
  if (pre.blocked || pre.decision == ApprovalDecision::Deny) return false;
  if (pre.decision == ApprovalDecision::AskUser) return true;
  const bool wider_escalation =
      isStrictlyWiderSandboxRequest(jsonStrOr(pre.parsed_args, "sandbox_permissions"), effective_mode);
  if (wider_escalation && pre.decision != ApprovalDecision::Allow) return true;
  // 外层 Auto 回复整批已获准：程序内子调用由该次审查覆盖，不再重复人工弹窗
  return !env.auto_reviewed && pre.decision == ApprovalDecision::Undecided && pre.is_mutating &&
         !isWorkspaceWriteAutoAllowed(pre, env, effective_mode);
}

int64_t extractExplicitTimeoutMs(const nlohmann::json& args, int64_t max_timeout_ms) noexcept {
  if (!args.is_object()) return 0;
  const int64_t cap = std::max<int64_t>(max_timeout_ms, 1000);
  for (const char* k : {"timeout_ms", "timeoutMs", "timeout"}) {
    if (args.contains(k) && args[k].is_number_integer()) {
      const int64_t v = args[k].get<int64_t>();
      if (v > 0) return std::min<int64_t>(v, cap) + 15'000;
    }
  }
  return 0;
}

// 异常与早退排空守卫：确保所有在途工作线程池任务与嵌套独立线程全部汇合后再销毁栈帧局部变量
struct InFlightDrainGuard {
  std::mutex& mu;
  std::condition_variable& cv;
  size_t& active;
  std::vector<std::thread>& threads;
  ~InFlightDrainGuard() {
    {
      std::unique_lock lk(mu);
      cv.wait(lk, [&]() { return active == 0; });
    }
    for (auto& t : threads) {
      if (t.joinable()) t.join();
    }
  }
};

// 将成功工具结果（或 PTC 外层汇总的已成功 load_tools）meta.loadedTools 中的规范 MCP 工具名并入活跃集合
void absorbLoadedMcpTools(const ToolResult& tr, std::unordered_set<std::string>& target) {
  if (!tr.meta.has_value() || !tr.meta->is_object()) return;
  const auto cit = tr.meta->find("cardType");
  const bool is_ptc_card =
      (cit != tr.meta->end() && cit->is_string() && cit->get_ref<const std::string&>() == "ptc");
  if (tr.is_error && !is_ptc_card) return;
  const auto it = tr.meta->find("loadedTools");
  if (it == tr.meta->end() || !it->is_array()) return;
  for (const auto& item : *it) {
    if (item.is_string() && !item.get_ref<const std::string&>().empty()) {
      target.insert(item.get<std::string>());
    }
  }
}

}  // namespace

ToolDeadlineWatchdog& sharedToolDeadlineWatchdog() {
  static ToolDeadlineWatchdog instance;
  return instance;
}

void setDefaultMaxParallelToolCalls(size_t limit) noexcept {
  g_default_max_parallel_tool_calls.store(std::max<size_t>(1, limit), std::memory_order_relaxed);
}

size_t defaultMaxParallelToolCalls() noexcept {
  return g_default_max_parallel_tool_calls.load(std::memory_order_relaxed);
}

ToolDeadlineWatchdog::~ToolDeadlineWatchdog() {
  stop();
}

uint64_t ToolDeadlineWatchdog::arm(std::chrono::steady_clock::time_point deadline,
                                   std::function<void()> on_timeout) {
  uint64_t t = 0;
  {
    std::scoped_lock lk(mu_);
    t = next_ticket_++;
    entries_.push_back(Entry{t, deadline, std::move(on_timeout)});
    ensureStartedLocked();
  }
  cv_.notify_one();
  return t;
}

void ToolDeadlineWatchdog::disarm(uint64_t ticket) {
  if (ticket == 0) return;
  std::scoped_lock lk(mu_);
  entries_.erase(std::remove_if(entries_.begin(), entries_.end(),
                                [&](const Entry& e) { return e.ticket == ticket; }),
                 entries_.end());
}

void ToolDeadlineWatchdog::stop() {
  {
    std::scoped_lock lk(mu_);
    stopping_ = true;
    entries_.clear();
  }
  cv_.notify_all();
  if (worker_.joinable()) worker_.join();
}

void ToolDeadlineWatchdog::ensureStartedLocked() {
  if (started_) return;
  started_ = true;
  worker_ = std::thread([this]() { loop(); });
}

void ToolDeadlineWatchdog::loop() {
  while (true) {
    std::vector<std::function<void()>> expired;
    {
      std::unique_lock lk(mu_);
      if (stopping_) return;
      if (entries_.empty()) {
        cv_.wait(lk, [this]() { return stopping_ || !entries_.empty(); });
        continue;
      }
      auto earliest = entries_.front().deadline;
      for (const auto& e : entries_) {
        if (e.deadline < earliest) earliest = e.deadline;
      }
      const auto now = std::chrono::steady_clock::now();
      if (now < earliest) {
        cv_.wait_until(lk, earliest);
        continue;
      }
      for (auto it = entries_.begin(); it != entries_.end();) {
        if (it->deadline <= now) {
          if (it->on_timeout) expired.push_back(std::move(it->on_timeout));
          it = entries_.erase(it);
        } else {
          ++it;
        }
      }
    }
    for (auto& fn : expired) fn();
  }
}

Result<BatchExecutionOutcome> executeToolBatch(
    const std::vector<llm::ContentBlock>& tool_calls,
    const BatchExecutionEnv& env) {
  BatchExecutionOutcome outcome;
  if (tool_calls.empty()) return outcome;

  struct CallSlot {
    size_t index = 0;
    const llm::ContentBlock* raw = nullptr;
    std::shared_ptr<ITool> tool;
    nlohmann::json parsed_args = nlohmann::json::object();
    bool parse_ok = true;
    std::string parse_err;
    compat::SessionSeq call_seq = 0;
    ToolPreExecuteContext pre;
    std::shared_ptr<IExecutionWorld> target_world;
    int64_t effective_timeout_ms = 0;
    std::unordered_set<std::string> loaded_mcp_snapshot;
    bool runnable = false;
    bool finished = false;
    ToolResult result;
  };

  const size_t total = tool_calls.size();
  const size_t max_par = std::max<size_t>(1, env.max_parallel);
  ToolActivationContext batch_act_ctx;
  batch_act_ctx.preset = env.preset;
  batch_act_ctx.delegation_depth = env.session.delegation_depth;
  batch_act_ctx.plan_mode = env.session.plan_mode;
  batch_act_ctx.plan_entered = env.plan_entered;
  batch_act_ctx.model_supports_images = env.model_supports_images;
  batch_act_ctx.team_mode = env.team_mode;
  batch_act_ctx.loaded_skills = env.loaded_skills;
  batch_act_ctx.session_id = env.session.session_id;
  batch_act_ctx.loaded_mcp_tools = env.loaded_mcp_tools;
  std::vector<CallSlot> slots(total);
  for (size_t i = 0; i < total; ++i) {
    slots[i].index = i;
    slots[i].raw = &tool_calls[i];
    slots[i].tool = env.tools ? env.tools->find(tool_calls[i].tool_name) : nullptr;
    try {
      slots[i].parsed_args = tool_calls[i].tool_arguments.empty()
                                 ? nlohmann::json::object()
                                 : nlohmann::json::parse(tool_calls[i].tool_arguments);
      if (!slots[i].parsed_args.is_object()) {
        slots[i].parse_ok = false;
        slots[i].parse_err = "Tool arguments must be a JSON object";
        slots[i].parsed_args = nlohmann::json::object();
      }
    } catch (const std::exception& e) {
      slots[i].parse_ok = false;
      slots[i].parse_err = std::string("Invalid JSON arguments: ") + e.what();
    }
  }

  std::vector<llm::Message> batch_deferred_messages;
  std::mutex custom_ev_mu;
  std::mutex pool_mu;
  std::condition_variable pool_cv;
  size_t in_flight = 0;
  std::vector<std::thread> nested_workers;
  InFlightDrainGuard drain_guard{pool_mu, pool_cv, in_flight, nested_workers};

  auto appendSafeEvent = [&](compat::SessionEvent ev) -> Result<compat::SessionSeq> {
    std::scoped_lock lk(custom_ev_mu);
    return env.append_event(std::move(ev));
  };
  // Auto 权限模式：整批调用共用一次回复级审查；集成不可用时整批安全拒绝。
  bool batch_auto_reviewed = false, batch_auto_allowed = false;
  std::vector<ToolBatchVerdict> batch_verdicts;
  // 会话记录为 auto（含 pin_approval_never 的委派子代理）都必须经过批级自动审查或安全拒绝
  if (env.auto_session || env.approval_policy == "auto") {
    auto review = detail::runBatchAutoReview(env, tool_calls);
    batch_auto_reviewed = review.reviewed; batch_auto_allowed = review.allowed;
    batch_verdicts = std::move(review.verdicts);
  }

  auto settleOneSlot = [&](CallSlot& cs) -> Result<void> {
    const auto& tc = *cs.raw;
    ToolResult tr = std::move(cs.result);

    // Auto 模式：把每调用的审查事实写入结果 meta.autoReview，供工具行渲染盾牌/风险等级
    if (batch_auto_reviewed && cs.index < batch_verdicts.size()) {
      const auto& v = batch_verdicts[cs.index];
      if (!tr.meta.has_value() || tr.meta->is_null()) tr.meta = nlohmann::json::object();
      if (tr.meta->is_object()) (*tr.meta)["autoReview"] = detail::autoReviewMetaOf(v);
    }

    // 无论正常执行还是预检/审批拦截，均统一运行 PostExecute 瀑布钩子
    if (env.bus) {
      ToolPostExecuteContext post_ctx{
          env.session, env.turn, env.step, tc.tool_name, tc.tool_call_id,
          cs.pre.parsed_args, std::move(tr)};
      env.bus->runWaterfall<ToolPostExecuteContext>(post_ctx, [](ToolPostExecuteContext&) {});
      tr = std::move(post_ctx.result);
    }

    // 即时吸收按需加载成功的 MCP 工具，保证同一 Step 后续槽位立即可用
    absorbLoadedMcpTools(tr, batch_act_ctx.loaded_mcp_tools);

    if (!tr.is_error && tc.tool_name == "present" &&
        tr.meta.has_value() && tr.meta->is_object() &&
        (tr.meta->contains("files") || tr.meta->contains("deliverables"))) {
      const auto& files_val = tr.meta->contains("files") ? (*tr.meta)["files"] : (*tr.meta)["deliverables"];
      auto r = appendSafeEvent({"deliverables/presented", 0, nowMs(),
                                {{"turn", env.turn}, {"callId", tc.tool_call_id}, {"files", files_val}}});
      if (!r) return r.error();
    }

    // 在 post-execute 阶段统计重复工具重试（涵盖被拒绝的调用），
    // 并作为独立 user/message（source.kind="repeat-tool-reminder"）投递，不篡改原始 tool/result 输出
    if (env.repeat_reminder) {
      if (auto rem = env.repeat_reminder->observe(tc.tool_name, tc.tool_arguments)) {
        llm::Message rm;
        rm.role = llm::Message::Role::User;
        rm.source = {{"kind", "repeat-tool-reminder"}, {"tool", tc.tool_name}, {"callId", tc.tool_call_id}};
        rm.content.push_back({llm::ContentBlock::Type::Text, std::move(*rem)});
        batch_deferred_messages.push_back(std::move(rm));
      }
    }

    if (env.attachments) {
      size_t inline_imgs = 0;
      for (const auto& blk : tr.extra_blocks) {
        if (blk.type == llm::ContentBlock::Type::Image && !blk.image_offloaded) ++inline_imgs;
      }
      tr.output = applySpillPolicy(tr.output, *env.attachments, env.context_gov, tc.tool_name, inline_imgs);
    }
    if (tr.conclude_turn) {
      outcome.conclude_turn = true;
    }
    if (tr.next_plan_mode.has_value()) {
      outcome.next_plan_mode = tr.next_plan_mode;
    }
    for (auto& dm : tr.deferred_messages) {
      batch_deferred_messages.push_back(std::move(dm));
    }

    llm::Message tr_msg;
    tr_msg.role = llm::Message::Role::Tool;
    tr_msg.tool_call_id = tc.tool_call_id;
    tr_msg.tool_name = tc.tool_name;
    tr_msg.is_error = tr.is_error;
    tr_msg.source = {{"kind", "tool"}, {"callId", tc.tool_call_id}};
    tr_msg.content.push_back({llm::ContentBlock::Type::Text, tr.output});
    for (auto& blk : tr.extra_blocks) tr_msg.content.push_back(std::move(blk));

    const bool was_cancelled = env.turn_stop.stop_requested() && !cs.runnable;
    compat::SessionEvent res_ev;
    res_ev.type = "tool/result";
    res_ev.time_ms = nowMs();
    res_ev.surface_op = true;
    res_ev.source_event_seqs = {cs.call_seq};
    res_ev.data = {{"turn", env.turn}, {"step", env.step}, {"message", llm::messageToJson(tr_msg)}};
    if (tr.meta.has_value()) res_ev.data["meta"] = *tr.meta;
    if (tr.is_error) {
      const std::string error_name = tr.error_name.empty() ? tc.tool_name : tr.error_name;
      const std::string error_code =
          tr.error_code.empty() ? (was_cancelled ? "CANCELLED" : "TOOL_ERROR") : tr.error_code;
      // Auto 错误码下 error.reason 对齐上游：拒绝为 rationale，停止为被拒理由列表，失败/用户拒绝为技术原因；
      // 其余工具错误继续使用完整输出正文。
      const bool auto_reason = batch_auto_reviewed && cs.index < batch_verdicts.size() &&
                               !batch_verdicts[cs.index].error_reason.empty();
      res_ev.data["error"] = {
          {"name", error_name},
          {"code", error_code},
          {"reason", auto_reason ? batch_verdicts[cs.index].error_reason : tr.output},
      };
    }
    if (auto r = appendSafeEvent(std::move(res_ev)); !r) return r.error();

    if (env.emit_stream) {
      StreamUpdate tend;
      tend.kind = StreamUpdate::Kind::ToolCallFinished;
      tend.turn = env.turn;
      tend.step = env.step;
      tend.call_id = tc.tool_call_id;
      tend.tool_name = tc.tool_name;
      tend.is_error = tr.is_error;
      tend.text = tr.output;
      env.emit_stream(tend);
    }
    return Result<void>::success();
  };

  auto executeOneRunnable = [&](size_t idx) -> ToolResult {
    auto& cs = slots[idx];
    const auto& tc = *cs.raw;

    const bool is_run_code = (env.execution_mode == ToolExecutionMode::Ptc && tc.tool_name == "run_code");
    ToolResult tr;
    if (is_run_code) {
      // run_code 由 PtcToolExecutor 独占解析 timeoutMs 并挂接看门狗，避免与外层看门狗撞车混淆取消与超时
      BatchExecutionEnv run_env = env;
      // 外层批级审查已放行时，程序内子调用不再重复审查或弹人工审批（仍保留其他权限钩子）
      run_env.auto_reviewed = env.auto_reviewed || batch_auto_allowed;
      run_env.loaded_mcp_tools = cs.loaded_mcp_snapshot;
      std::shared_ptr<IExecutionWorld> program_world = cs.target_world ? cs.target_world
          : (env.resolve_world ? env.resolve_world() : nullptr);
      std::shared_ptr<IExecutionWorld> call_world = program_world;
      // run_code 程序内工具固定继承外层目标世界快照；获批提权只作用于同主机世界克隆，
      // 内层审批按各目标世界 sandboxMode 判定，提权不外溢到其他主机；提权运行使用临时 PTC 环境。
      const std::string outer_sp = jsonStrOr(cs.pre.parsed_args, "sandbox_permissions");
      const SandboxMode base_mode = program_world ? program_world->sandboxMode() : env.sandbox_mode;
      if (program_world && !outer_sp.empty() && isStrictlyWiderSandboxRequest(outer_sp, base_mode)) {
        const SandboxMode target_mode = sandboxModeForRequest(outer_sp, base_mode);
        if (target_mode != base_mode) {
          auto widened = program_world->cloneForSandboxMode(target_mode);
          if (widened) {
            call_world = std::move(widened);
            run_env.ptc_escalated = true;
          }
        }
      }
      run_env.resolve_world = [call_world]() -> std::shared_ptr<IExecutionWorld> { return call_world; };
      try {
        tr = PtcToolExecutor::executeRunCode(tc.tool_call_id, cs.pre.parsed_args, run_env, env.turn_stop);
      } catch (const std::exception& ex) {
        tr.is_error = true;
        tr.output = std::string("Tool threw exception: ") + ex.what();
      }
      if (!cs.pre.injected_reminder.empty()) {
        tr.output.append("\n\n").append(cs.pre.injected_reminder);
      }
      return tr;
    }

    struct CallTimeoutState {
      std::stop_source stop_src;
      std::atomic<bool> timed_out{false};
    };
    auto timeout_state = std::make_shared<CallTimeoutState>();
    std::stop_callback turn_cancel_forward(env.turn_stop, [timeout_state]() {
      timeout_state->stop_src.request_stop();
    });

    uint64_t timer_ticket = 0;
    const int64_t timeout_ms = cs.effective_timeout_ms;
    if (timeout_ms > 0 && !(cs.tool && cs.tool->managesOwnTimeout())) {
      const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
      timer_ticket = sharedToolDeadlineWatchdog().arm(deadline, [timeout_state]() {
        timeout_state->timed_out.store(true, std::memory_order_release);
        timeout_state->stop_src.request_stop();
      });
    }

    try {
      ToolExecutionContext exec_ctx;
      exec_ctx.session_id = env.session.session_id;
      exec_ctx.workspace_root = cs.target_world && cs.target_world->isRemote()
                                    ? cs.target_world->workspaceRoot() : env.session.workspace_uri;
      exec_ctx.call_id = tc.tool_call_id;
      exec_ctx.preset = env.preset;
      exec_ctx.delegation_depth = env.session.delegation_depth;
      exec_ctx.plan_mode = cs.pre.plan_mode;
      exec_ctx.is_direct_human_turn = env.is_direct_human_turn;
      exec_ctx.consecutive_goal_rounds = env.consecutive_goal_rounds;
      exec_ctx.model_supports_images = env.model_supports_images;
      exec_ctx.dsh_home = env.dsh_home;
      exec_ctx.stop = timeout_state->stop_src.get_token();
      exec_ctx.steer_stop = env.steer_stop;
      exec_ctx.world = cs.target_world ? cs.target_world
                                       : (env.resolve_world ? env.resolve_world() : nullptr);
      exec_ctx.attachments = env.attachments;
      exec_ctx.interaction = env.interaction;
      // 工具自身再起 PTC 程序（如 cua_run_code）时继承外层批级放行标记，内层子调用不再审查或弹人工审批
      BatchExecutionEnv call_env = env;
      call_env.auto_reviewed = env.auto_reviewed || batch_auto_allowed;
      exec_ctx.batch_env = &call_env;
      exec_ctx.emit_session_event = [&](std::string_view ev_type, nlohmann::json ev_data) {
        if (!canEmitCustomSessionEvent(ev_type)) return;
        compat::SessionEvent ev{std::string(ev_type), 0, nowMs(), std::move(ev_data)};
        if (!compat::isUpstreamKnownSessionEventType(ev.type)) ev.ignorable = true;
        (void)appendSafeEvent(std::move(ev));
      };
      exec_ctx.invoke_guarded_subcall = [&](std::string_view sub_id,
                                            std::string_view sub_tool_name,
                                            const nlohmann::json& sub_args,
                                            std::stop_token sub_stop) -> ToolResult {
        std::stop_source linked_stop;
        const auto parent_tok = timeout_state->stop_src.get_token();
        std::stop_callback p_cb(parent_tok, [&linked_stop]() { linked_stop.request_stop(); });
        std::stop_callback s_cb(sub_stop, [&linked_stop]() { linked_stop.request_stop(); });
        SubCallWaveItem item{tc.tool_call_id + ":wf:" + std::string(sub_id),
                             std::string(sub_tool_name),
                             sub_args};
        BatchExecutionEnv sub_env = env;
        sub_env.loaded_mcp_tools = cs.loaded_mcp_snapshot;
        auto wave_res = executeGuardedSubCallWave(
            tc.tool_call_id, {std::move(item)}, sub_env, linked_stop.get_token(), tc.tool_name);
        return wave_res.empty() ? ToolResult{"Subcall produced no result", true}
                                : std::move(wave_res.front());
      };
      tr = cs.tool->execute(cs.pre.parsed_args, exec_ctx);
    } catch (const std::exception& ex) {
      tr.is_error = true;
      tr.output = std::string("Tool threw exception: ") + ex.what();
    }
    sharedToolDeadlineWatchdog().disarm(timer_ticket);

    if (timeout_state->timed_out.load(std::memory_order_acquire) &&
        !env.turn_stop.stop_requested() && tr.output.empty()) {
      tr.is_error = true;
      tr.output = "Tool '" + tc.tool_name + "' timed out after " + std::to_string(timeout_ms) + " ms";
    }
    if (!cs.pre.injected_reminder.empty()) {
      tr.output.append("\n\n").append(cs.pre.injected_reminder);
    }
    return tr;
  };

  size_t next_admit = 0;
  size_t next_settle = 0;

  auto flushCompletedPrefix = [&]() -> Result<void> {
    while (next_settle < next_admit) {
      bool ready = false;
      {
        std::scoped_lock lk(pool_mu);
        ready = slots[next_settle].finished;
      }
      if (!ready) break;
      if (auto sr = settleOneSlot(slots[next_settle]); !sr) return sr;
      ++next_settle;
    }
    return Result<void>::success();
  };

  // 滚动有界并发调度池（max_parallel = 10）：
  // 1) 准入前实时重查 isConcurrencySafe(args)，变更型工具先排空在途只读任务再独占执行；
  // 2) 只读任务提交至专用 globalToolWorkerPool，任一槽位完成立即补入后续调用并流式结算连续前缀。
  while (next_settle < total) {
    if (auto fr = flushCompletedPrefix(); !fr) return fr.error();
    if (next_settle >= total) break;

    if (next_admit < total) {
      auto& cs = slots[next_admit];
      const auto& tc = *cs.raw;
      const bool is_ptc_mode = (env.execution_mode == ToolExecutionMode::Ptc);
      const bool is_run_code = (is_ptc_mode && tc.tool_name == "run_code");
      const bool conc_safe = (!is_run_code && cs.tool && cs.parse_ok)
                                 ? cs.tool->isConcurrencySafe(cs.parsed_args)
                                 : false;

      bool can_admit = false;
      {
        std::scoped_lock lk(pool_mu);
        can_admit = conc_safe ? (in_flight < max_par) : (in_flight == 0);
      }

      if (can_admit) {
        ++next_admit;
        const bool cancelled_now = env.turn_stop.stop_requested();
        if (cancelled_now) outcome.aborted = true;

        {
          auto r = appendSafeEvent({"tool/call",
                                    0,
                                    nowMs(),
                                    {{"turn", env.turn},
                                     {"step", env.step},
                                     {"callId", tc.tool_call_id},
                                     {"name", tc.tool_name},
                                     {"arguments", tc.tool_arguments}}});
          if (!r) return r.error();
          cs.call_seq = r.value();
        }

        if (env.emit_stream) {
          StreamUpdate tstart;
          tstart.kind = StreamUpdate::Kind::ToolCallStarted;
          tstart.turn = env.turn;
          tstart.step = env.step;
          tstart.call_id = tc.tool_call_id;
          tstart.tool_name = tc.tool_name;
          tstart.text = tc.tool_arguments;
          env.emit_stream(tstart);
        }

        auto& pre = cs.pre;
        pre.session_id = env.session.session_id;
        pre.workspace_root = env.session.workspace_uri;
        pre.delegation_depth = env.session.delegation_depth;
        pre.tool_name = tc.tool_name;
        pre.call_id = tc.tool_call_id;
        pre.raw_arguments = tc.tool_arguments;
        pre.is_mutating = is_run_code ? false : (cs.tool ? cs.tool->isMutating() : false);
        pre.plan_mode = env.session.plan_mode;
        pre.stop = env.turn_stop;
        pre.parsed_args = cs.parsed_args;
        cs.target_world = resolveCallWorld(env, tc.tool_name);
        if (cs.target_world && cs.target_world->isRemote()) pre.workspace_root = cs.target_world->workspaceRoot();
        const SandboxMode effective_mode = cs.target_world ? cs.target_world->sandboxMode() : env.sandbox_mode;

        if (cancelled_now) {
          cs.result = {"Tool execution cancelled by user", true};
          cs.finished = true;
          continue;
        }
        if (outcome.conclude_turn) {
          cs.result = {"Skipped because an earlier tool concluded the current turn", true};
          cs.finished = true;
          continue;
        }
        // 批级裁决优先于工具可见性/预检：被拒批次内所有调用都不执行，但仍按调用顺序落盘错误结果
        if (batch_auto_reviewed &&
            detail::applyBatchVerdict(batch_verdicts[cs.index], cs.result, outcome.aborted)) {
          cs.finished = true;
          continue;
        }
        if (is_ptc_mode && !is_run_code) {
          cs.result = {"UNKNOWN_TOOL_IN_PTC: Tool '" + tc.tool_name +
                           "' is an SDK binding and cannot be called directly in PTC mode. Invoke `tools." +
                           tc.tool_name + "(...)` inside `run_code`.",
                       true};
          cs.finished = true;
          continue;
        }
        if (!is_run_code && (!cs.tool || !cs.tool->isEnabled(batch_act_ctx) ||
                             !env.tool_filter.accepts(cs.tool->schema().name, env.preset))) {
          cs.result = {"Unknown or inactive tool: " + tc.tool_name, true};
          cs.finished = true;
          continue;
        }
        if (!cs.parse_ok) {
          pre.propose(ApprovalDecision::Deny, cs.parse_err);
        }
        if (!pre.blocked) {
          if (auto denial = execHostDenialFor(env, pre, cs.target_world)) {
            recordExecHostDenial(pre, std::move(*denial));
          }
        }
        // Plan 模式通过双段提示词与常规沙箱/审批流约束执行边界，保留只读 Shell 探测能力
        if (!pre.blocked && env.bus) {
          env.bus->runWaterfall<ToolPreExecuteContext>(pre, [](ToolPreExecuteContext&) {});
          if (pre.blocked && pre.decision != ApprovalDecision::Deny) {
            pre.decision = ApprovalDecision::Deny;
          }
        }
        // 预检钩子（如 AutoReview）耗时期间若用户已点停止，立即短路绝不进入审批弹窗
        if (env.turn_stop.stop_requested()) {
          outcome.aborted = true;
          pre.propose(ApprovalDecision::Deny, "Tool execution cancelled by user");
        }
        // 批级审查已放行：仅在逐调用权限钩子均未收紧时提供 Allow；其他钩子的 AskUser/Deny 单调保留
        if (batch_auto_allowed && !pre.blocked && pre.decision == ApprovalDecision::Undecided) {
          pre.propose(ApprovalDecision::Allow, "Auto review approved the batch");
        }

        const bool need_human_approval = needsHumanApproval(pre, env, effective_mode);

        if (need_human_approval) {
          const std::string approval_id = crypto::randomUuidV4();
          (void)appendSafeEvent({"approval/asked", 0, nowMs(),
                                 {{"id", approval_id}, {"toolName", tc.tool_name}, {"callId", tc.tool_call_id}}});
          bool approved = false;
          std::string deny_reason;
          std::string outcome_str = "rejected";
          // 仅子代理/无头锁死审批或非显式 AskUser 钩子在 never 策略下硬拒；交互式 danger-full-access 允许显式安全钩子弹窗
          if (env.pin_approval_never ||
              (env.approval_policy == "never" && pre.decision != ApprovalDecision::AskUser)) {
            deny_reason = "APPROVAL_DENIED: Session approval policy is 'never'.";
          } else if (!env.approval_cb) {
            outcome_str = "unavailable";
            deny_reason = "APPROVAL_UNAVAILABLE: Tool '" + tc.tool_name +
                          "' requires user approval, but no interactive approval gate is attached.";
          } else {
            approved = env.approval_cb(pre, deny_reason);
            if (approved) outcome_str = "allowed-once";
            else if (env.turn_stop.stop_requested()) outcome_str = "cancelled";
            if (!approved && deny_reason.empty()) deny_reason = "User denied tool execution";
          }
          (void)appendSafeEvent({"approval/decided", 0, nowMs(),
                                 {{"id", approval_id}, {"outcome", outcome_str}}});
          if (!approved) {
            pre.propose(ApprovalDecision::Deny, deny_reason);
          }
        }

        if (pre.blocked || pre.decision == ApprovalDecision::Deny) {
          cs.result = {pre.block_reason.empty() ? "Tool execution denied" : pre.block_reason, true};
          cs.result.error_name = pre.error_name;
          cs.result.error_code = pre.error_code;
          cs.finished = true;
          continue;
        }

        cs.runnable = true;
        // 在主线程准入阶段冻结本槽位的超时与已加载 MCP 工具快照，避免工作线程与主线程并发访问 batch_act_ctx
        cs.loaded_mcp_snapshot = batch_act_ctx.loaded_mcp_tools;
        if (!is_run_code && cs.tool) {
          int64_t t_ms = cs.tool->defaultTimeoutMs(batch_act_ctx);
          if (const int64_t explicit_t = extractExplicitTimeoutMs(cs.pre.parsed_args, cs.tool->maxTimeoutMs());
              explicit_t > 0) {
            t_ms = std::max(t_ms, explicit_t);
          }
          cs.effective_timeout_ms = t_ms;
        }
        const size_t launch_idx = cs.index;
        if (!conc_safe) {
          // 独占/变更型工具在排空在途只读任务后同步执行并立即结算，杜绝后续调用越过屏障并发抢跑
          cs.result = executeOneRunnable(launch_idx);
          cs.finished = true;
        } else {
          auto runSlotTask = [&, launch_idx]() {
            ToolResult r = executeOneRunnable(launch_idx);
            std::scoped_lock lk(pool_mu);
            slots[launch_idx].result = std::move(r);
            slots[launch_idx].finished = true;
            --in_flight;
            // 在持锁期间通知条件变量，杜绝主线程提前退栈销毁 pool_cv 导致的 UAF
            pool_cv.notify_one();
          };
          {
            std::scoped_lock lk(pool_mu);
            ++in_flight;
          }
          try {
            // 会重入 AgentLoop/executeToolBatch 的嵌套编排工具使用独立受控线程，严禁占用固定叶子池导致饥饿死锁
            if (cs.tool && cs.tool->spawnsNestedTurn()) {
              nested_workers.emplace_back(std::move(runSlotTask));
            } else {
              globalToolWorkerPool().post(std::move(runSlotTask));
            }
          } catch (...) {
            std::scoped_lock lk(pool_mu);
            --in_flight;
            pool_cv.notify_one();
            throw;
          }
        }
        continue;
      }
    }

    // 等待任一在途工具完成
    std::unique_lock lk(pool_mu);
    pool_cv.wait(lk, [&]() {
      if (next_settle < next_admit && slots[next_settle].finished) return true;
      if (next_admit < total && in_flight == 0) return true;
      if (next_admit < total && in_flight < max_par) {
        const auto& next_cs = slots[next_admit];
        const bool next_conc = (next_cs.tool && next_cs.parse_ok &&
                                !(env.execution_mode == ToolExecutionMode::Ptc && next_cs.raw->tool_name == "run_code"))
                                   ? next_cs.tool->isConcurrencySafe(next_cs.parsed_args)
                                   : false;
        if (next_conc) return true;
      }
      return in_flight == 0;
    });
  }

  if (!outcome.aborted) {
    for (auto& dm : batch_deferred_messages) {
      if (dm.role == llm::Message::Role::Tool) continue;
      if (!dm.source.is_object()) dm.source = {{"kind", "tool-deferred"}};
      outcome.deferred_messages.push_back(std::move(dm));
    }
  }

  if (env.turn_stop.stop_requested()) outcome.aborted = true;
  return outcome;
}

std::vector<ToolResult> executeGuardedSubCallWave(
    const std::string& root_call_id,
    const std::vector<SubCallWaveItem>& items,
    const BatchExecutionEnv& env,
    std::stop_token run_stop,
    std::string_view caller_label,
    std::optional<std::chrono::steady_clock::time_point> parent_deadline) {
  const size_t total = items.size();
  std::vector<ToolResult> final_results(total);
  if (total == 0) return final_results;

  struct SubPrepared {
    std::shared_ptr<ITool> tool;
    std::string canonical_name;
    nlohmann::json args;
    bool concurrency_safe = false;
    bool started = false;  // 精确绑定 tool/ptc-dispatch-start 与 tool/ptc-dispatch 1:1 配对
    bool runnable = false;
    std::shared_ptr<IExecutionWorld> target_world;
    ToolPreExecuteContext pre;
    ToolResult immediate;
  };

  ToolActivationContext act_ctx;
  act_ctx.preset = env.preset;
  act_ctx.caller_tool = std::string(caller_label);
  act_ctx.delegation_depth = env.session.delegation_depth;
  act_ctx.plan_mode = env.session.plan_mode;
  act_ctx.plan_entered = env.plan_entered;
  act_ctx.model_supports_images = env.model_supports_images;
  act_ctx.team_mode = env.team_mode;
  act_ctx.loaded_skills = env.loaded_skills;
  act_ctx.session_id = env.session.session_id;
  act_ctx.loaded_mcp_tools = env.loaded_mcp_tools;
  ScopedToolFilter sub_filter = env.tool_filter;

  std::vector<SubPrepared> prep(total);
  for (size_t i = 0; i < total; ++i) {
    prep[i].args = items[i].args.is_object() ? items[i].args : nlohmann::json::object();
    // 嵌套 PTC 内层工具不接受提权参数（提权只在外层 run_code 一次完成）；旧程序传入时无条件移除两个字段
    if (prep[i].args.contains("sandbox_permissions")) prep[i].args.erase("sandbox_permissions");
    if (prep[i].args.contains("justification")) prep[i].args.erase("justification");
    prep[i].tool = env.tools ? env.tools->find(items[i].tool_name) : nullptr;
    prep[i].canonical_name = prep[i].tool ? prep[i].tool->schema().name : items[i].tool_name;
    if (prep[i].tool && prep[i].tool->isEnabled(act_ctx) &&
        sub_filter.accepts(prep[i].canonical_name, env.preset)) {
      prep[i].concurrency_safe = prep[i].tool->isConcurrencySafe(prep[i].args);
    }
  }

  std::mutex ev_mu;
  auto emitLogEvent = [&](std::string type, nlohmann::json data, bool notify_ui) {
    std::scoped_lock lk(ev_mu);
    compat::SessionEvent ev{std::move(type), 0, nowMs(), std::move(data)};
    if (!compat::isUpstreamKnownSessionEventType(ev.type)) ev.ignorable = true;
    if (env.append_event) (void)env.append_event(ev);
    if (notify_ui && env.emit_stream) {
      StreamUpdate u;
      u.kind = StreamUpdate::Kind::EventAppended;
      u.turn = env.turn;
      u.step = env.step;
      u.event = std::move(ev);
      env.emit_stream(u);
    }
  };

  size_t cursor = 0;
  while (cursor < total) {
    size_t wave_end = cursor + 1;
    if (prep[cursor].concurrency_safe) {
      while (wave_end < total && prep[wave_end].concurrency_safe) ++wave_end;
    }

    for (size_t i = cursor; i < wave_end; ++i) {
      auto& sp = prep[i];
      const auto& spec = items[i];
      if (run_stop.stop_requested()) {
        sp.immediate = {"Subcall aborted", true};
        continue;
      }

      sp.started = true;
      emitLogEvent("tool/ptc-dispatch-start",
                   {{"rootCallId", root_call_id},
                    {"parentCallId", root_call_id},
                    {"subCallId", spec.sub_call_id},
                    {"name", sp.canonical_name},
                    {"arguments", sp.args}},
                   false);
      if (env.emit_stream) {
        StreamUpdate ts;
        ts.kind = StreamUpdate::Kind::ToolCallStarted;
        ts.turn = env.turn;
        ts.step = env.step;
        ts.call_id = spec.sub_call_id;
        ts.tool_name = std::string(caller_label) + " · " + sp.canonical_name;
        env.emit_stream(ts);
      }

      if (!sp.tool || !sp.tool->isEnabled(act_ctx) || !sub_filter.accepts(sp.canonical_name, env.preset)) {
        sp.immediate = {"Tool '" + spec.tool_name + "' is not available in preset '" + env.preset + "'", true};
        continue;
      }

      auto& pre = sp.pre;
      pre.session_id = env.session.session_id;
      pre.workspace_root = env.session.workspace_uri;
      pre.delegation_depth = env.session.delegation_depth;
      pre.tool_name = sp.canonical_name;
      pre.call_id = spec.sub_call_id;
      pre.raw_arguments = sp.args.dump();
      pre.parsed_args = sp.args;
      pre.is_mutating = sp.tool->isMutating();
      pre.plan_mode = env.session.plan_mode;
      pre.stop = run_stop;
      sp.target_world = resolveCallWorld(env, sp.canonical_name);
      if (sp.target_world && sp.target_world->isRemote()) pre.workspace_root = sp.target_world->workspaceRoot();
      const SandboxMode effective_mode = sp.target_world ? sp.target_world->sandboxMode() : env.sandbox_mode;
      if (auto denial = execHostDenialFor(env, pre, sp.target_world)) recordExecHostDenial(pre, std::move(*denial));
      // 嵌套子调用通过提示词与常规沙箱/审批流约束执行边界
      if (!pre.blocked && env.bus) {
        env.bus->runWaterfall<ToolPreExecuteContext>(pre, [](ToolPreExecuteContext&) {});
        if (pre.blocked && pre.decision != ApprovalDecision::Deny) {
          pre.decision = ApprovalDecision::Deny;
        }
      }
      if (run_stop.stop_requested()) {
        pre.propose(ApprovalDecision::Deny, "Subcall aborted");
      }
      const bool need_approval = needsHumanApproval(pre, env, effective_mode);
      if (need_approval) {
        const std::string approval_id = crypto::randomUuidV4();
        emitLogEvent("approval/asked",
                     {{"id", approval_id}, {"toolName", sp.canonical_name}, {"callId", spec.sub_call_id}},
                     false);
        bool approved = false;
        std::string deny_reason;
        std::string outcome_str = "rejected";
        if (env.pin_approval_never ||
            (env.approval_policy == "never" && pre.decision != ApprovalDecision::AskUser)) {
          deny_reason = "APPROVAL_DENIED: Session approval policy is 'never'.";
        } else if (!env.approval_cb) {
          outcome_str = "unavailable";
          deny_reason = "APPROVAL_UNAVAILABLE: Tool '" + sp.canonical_name + "' requires user approval.";
        } else {
          approved = env.approval_cb(pre, deny_reason);
          if (approved) outcome_str = "allowed-once";
          else if (run_stop.stop_requested()) outcome_str = "cancelled";
          if (!approved && deny_reason.empty()) deny_reason = "User denied tool execution";
        }
        emitLogEvent("approval/decided",
                     {{"id", approval_id}, {"outcome", outcome_str}},
                     false);
        if (!approved) pre.propose(ApprovalDecision::Deny, deny_reason);
      }
      if (pre.blocked || pre.decision == ApprovalDecision::Deny) {
        sp.immediate = {pre.block_reason.empty() ? "Tool execution denied" : pre.block_reason, true};
        sp.immediate.error_name = pre.error_name;
        sp.immediate.error_code = pre.error_code;
      } else {
        sp.runnable = true;
      }
    }

    std::vector<size_t> run_idx;
    for (size_t i = cursor; i < wave_end; ++i) {
      if (prep[i].runnable) run_idx.push_back(i);
      else final_results[i] = std::move(prep[i].immediate);
    }

    auto runSub = [&](size_t idx) -> ToolResult {
      auto& sp = prep[idx];
      ToolExecutionContext exec_ctx;
      exec_ctx.session_id = env.session.session_id;
      exec_ctx.workspace_root = sp.target_world && sp.target_world->isRemote()
                                    ? sp.target_world->workspaceRoot() : env.session.workspace_uri;
      exec_ctx.call_id = items[idx].sub_call_id;
      exec_ctx.preset = env.preset;
      exec_ctx.delegation_depth = env.session.delegation_depth;
      exec_ctx.plan_mode = sp.pre.plan_mode;
      exec_ctx.is_direct_human_turn = env.is_direct_human_turn;
      exec_ctx.consecutive_goal_rounds = env.consecutive_goal_rounds;
      exec_ctx.model_supports_images = env.model_supports_images;
      exec_ctx.for_program = true;
      exec_ctx.dsh_home = env.dsh_home;
      exec_ctx.stop = run_stop;
      exec_ctx.steer_stop = env.steer_stop;
      exec_ctx.world = sp.target_world ? sp.target_world
                                       : (env.resolve_world ? env.resolve_world() : nullptr);
      exec_ctx.parent = ToolCallParent{
          root_call_id,
          exec_ctx.world ? exec_ctx.world->worldId() : std::string{"local"},
          parent_deadline,
      };
      exec_ctx.attachments = env.attachments;
      exec_ctx.interaction = env.interaction;
      exec_ctx.batch_env = const_cast<BatchExecutionEnv*>(&env);
      exec_ctx.emit_session_event = [&](std::string_view ev_type, nlohmann::json ev_data) {
        if (!canEmitCustomSessionEvent(ev_type)) return;
        emitLogEvent(std::string(ev_type), std::move(ev_data), false);
      };
      try {
        return sp.tool->execute(sp.pre.parsed_args, exec_ctx);
      } catch (const std::exception& ex) {
        return {"Tool threw exception: " + std::string(ex.what()), true};
      }
    };

    if (run_idx.size() == 1) {
      final_results[run_idx[0]] = runSub(run_idx[0]);
    } else if (run_idx.size() > 1) {
      const size_t max_w = std::min(std::max<size_t>(1, env.max_parallel), run_idx.size());
      const bool has_nested = std::any_of(run_idx.begin(), run_idx.end(), [&](size_t idx) {
        return prep[idx].tool && prep[idx].tool->spawnsNestedTurn();
      });
      std::mutex w_mu;
      std::condition_variable w_cv;
      std::atomic<size_t> next{0};
      size_t active_workers = 0;
      std::vector<std::thread> wave_threads;
      InFlightDrainGuard wave_drain{w_mu, w_cv, active_workers, wave_threads};

      for (size_t w = 0; w < max_w; ++w) {
        auto workerBody = [&]() {
          while (true) {
            const size_t k = next.fetch_add(1, std::memory_order_relaxed);
            if (k >= run_idx.size()) break;
            const size_t idx = run_idx[k];
            final_results[idx] = runSub(idx);
          }
          std::scoped_lock lk(w_mu);
          --active_workers;
          w_cv.notify_one();
        };
        {
          std::scoped_lock lk(w_mu);
          ++active_workers;
        }
        try {
          if (has_nested) {
            wave_threads.emplace_back(std::move(workerBody));
          } else {
            globalToolWorkerPool().post(std::move(workerBody));
          }
        } catch (...) {
          std::scoped_lock lk(w_mu);
          --active_workers;
          w_cv.notify_one();
          throw;
        }
      }
    }

    for (size_t i = cursor; i < wave_end; ++i) {
      auto& sp = prep[i];
      auto& tr = final_results[i];
      if (env.bus) {
        ToolPostExecuteContext post_ctx{
            env.session, env.turn, env.step, sp.canonical_name, items[i].sub_call_id,
            sp.pre.parsed_args, std::move(tr)};
        env.bus->runWaterfall<ToolPostExecuteContext>(post_ctx, [](ToolPostExecuteContext&) {});
        tr = std::move(post_ctx.result);
      }
      absorbLoadedMcpTools(tr, act_ctx.loaded_mcp_tools);
      if (!tr.is_error && sp.canonical_name == "present" &&
          tr.meta.has_value() && tr.meta->is_object() &&
          (tr.meta->contains("files") || tr.meta->contains("deliverables"))) {
        const auto& files_val = tr.meta->contains("files") ? (*tr.meta)["files"] : (*tr.meta)["deliverables"];
        emitLogEvent("deliverables/presented",
                     {{"turn", env.turn}, {"callId", items[i].sub_call_id}, {"files", files_val}},
                     true);
      }

      // 仅对已发出 tool/ptc-dispatch-start 的子调用写入 tool/ptc-dispatch，杜绝中止路径孤立事件
      if (sp.started) {
        // 保留正文换行，超长结果按 spill 生成内联头尾预览与落盘地址
        std::string log_output = tr.output;
        if (env.attachments) {
          size_t inline_imgs = 0;
          for (const auto& blk : tr.extra_blocks) {
            if (blk.type == llm::ContentBlock::Type::Image && !blk.image_offloaded) ++inline_imgs;
          }
          log_output = applySpillPolicy(tr.output, *env.attachments, env.context_gov, {}, inline_imgs);
        }
        nlohmann::json content = nlohmann::json::array({{
            {"type", "text"},
            {"text", std::move(log_output)},
        }});
        if (!tr.extra_blocks.empty()) {
          llm::Message extra_msg;
          extra_msg.role = llm::Message::Role::User;
          extra_msg.content = tr.extra_blocks;
          auto mj = llm::messageToJson(extra_msg);
          if (mj.contains("content") && mj["content"].is_array()) {
            for (auto& blk : mj["content"]) content.push_back(std::move(blk));
          }
        }
        nlohmann::json disp = {
            {"rootCallId", root_call_id},
            {"parentCallId", root_call_id},
            {"subCallId", items[i].sub_call_id},
            {"name", sp.canonical_name},
            {"arguments", sp.args},
            {"isError", tr.is_error},
            {"content", std::move(content)},
        };
        if (tr.meta.has_value()) disp["meta"] = *tr.meta;
        if (tr.is_error) {
          disp["error"] = {
              {"name", tr.error_name.empty() ? sp.canonical_name : tr.error_name},
              {"code", tr.error_code.empty() ? std::string("TOOL_ERROR") : tr.error_code},
              {"reason", tr.output},
          };
        }
        emitLogEvent("tool/ptc-dispatch", std::move(disp), (i + 1 == wave_end));
      }
    }
    cursor = wave_end;
  }
  return final_results;
}

}  // namespace dsh::agent
