#include "agent/agent_loop.h"
#include "agent/agent_loop_internal.h"

#include "agent/dynamic_skill_registry.h"
#include "agent/exec_host_policy.h"
#include "agent/goal_state.h"
#include "agent/latest_reminder.h"
#include "agent/preset_registry.h"
#include "agent/ptc_executor.h"
#include "agent/session_repair.h"
#include "agent/surface.h"
#include "agent/system_prompt.h"
#include "agent/todo_reminder.h"
#include "agent/token_meter.h"
#include "agent/tool_batch.h"
#include "agent/turn_maintenance.h"
#include "agent/workspace_changes.h"
#include "base/crypto.h"
#include "base/log.h"
#include "base/time_utils.h"
#include "base/utf.h"
#include "compat/ds_session_log_slice.h"
#include "compat/paths.h"
#include "llm/types.h"

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <unordered_set>

#if defined(_WIN32)
#  include <malloc.h>
#endif

namespace dsh::agent {

using namespace detail;

namespace {

// 判断会话是否已存在实际对话轮次或消息（空会话配置初始化不塞额外通知消息）
bool hasConversationHistory(const std::vector<compat::SessionEvent>& evs) noexcept {
  for (const auto& ev : evs) {
    if (ev.type == "user/message" || ev.type == "assistant/message" || ev.type == "turn/start") {
      return true;
    }
  }
  return false;
}

// 检查活跃表面尾部是否存在尚未配对 tool/result 的工具调用，避免运行中插入通知破坏协议邻接约束
bool hasUnpairedToolCalls(const std::vector<compat::SessionEvent>& evs) {
  const auto nodes = buildSurfaceNodes(evs);
  std::unordered_set<std::string> resolved_ids;
  for (auto it = nodes.rbegin(); it != nodes.rend(); ++it) {
    if (it->event_type == "tool/result") {
      if (!it->message.tool_call_id.empty()) resolved_ids.insert(it->message.tool_call_id);
      continue;
    }
    if (it->event_type == "assistant/message") {
      for (const auto& b : it->message.content) {
        if (b.type == llm::ContentBlock::Type::ToolCall && !b.tool_call_id.empty() &&
            !resolved_ids.contains(b.tool_call_id)) {
          return true;
        }
      }
    }
    break;
  }
  return false;
}

}  // namespace

bool compactEventForMemory(compat::SessionEvent& ev, bool keep_stream) {
  if (keep_stream || ev.type != "assistant/message" || !ev.data.is_object()) return false;
  if (!ev.data.contains("stream") || !ev.data.contains("message")) return false;
  const auto& arr = ev.data["stream"];
  if (arr.is_array()) {
    // 剥离大体积 stream 分片数组前，若缺少顶层 usage 或 firstTokenMs，先无损提取为轻量字段
    if (!ev.data.contains("usage") || !ev.data["usage"].is_object()) {
      for (auto it = arr.rbegin(); it != arr.rend(); ++it) {
        if (it->is_object() && it->value("type", std::string{}) == "chunk" &&
            it->contains("chunk") && (*it)["chunk"].is_object() &&
            (*it)["chunk"].value("type", std::string{}) == "usage" &&
            (*it)["chunk"].contains("usage") && (*it)["chunk"]["usage"].is_object()) {
          ev.data["usage"] = (*it)["chunk"]["usage"];
          break;
        }
      }
    }
    if (!ev.data.contains("firstTokenMs")) {
      const int64_t ft = llm::extractStreamFirstTokenMs(arr);
      if (ft > 0) ev.data["firstTokenMs"] = ft;
    }
  }
  ev.data.erase("stream");
  ev.raw_data_bytes = 0;
  return true;
}

bool isNonKernelTelemetryEvent(std::string_view type) noexcept {
  return type == "tool/ptc-dispatch" ||
         type == "tool/ptc-dispatch-start" ||
         type == "job/registered" ||
         type == "job/settled";
}

AgentLoop::AgentLoop(compat::SessionWriteHandle write_handle,
                     std::vector<compat::SessionEvent> initial_events,
                     std::shared_ptr<llm::ProviderRegistry> providers,
                     std::shared_ptr<ToolRegistry> tools,
                     std::shared_ptr<compat::AttachmentStore> attachments,
                     std::shared_ptr<EventBus> bus,
                     AgentOptions options)
    : write_handle_(std::move(write_handle)),
      providers_(std::move(providers)),
      tools_(std::move(tools)),
      attachments_(std::move(attachments)),
      bus_(std::move(bus)),
      options_(std::move(options)),
      events_(std::move(initial_events)),
      initial_next_seq_(write_handle_.nextSeq()),
      events_compacted_(options_.memory_compacted),
      plan_mode_(options_.plan_mode),
      plan_entered_(options_.plan_mode) {
  ptc_state_owner_ = "ptc-owner-" + crypto::randomUuidV4();
  if (options_.workspace_root.empty() && write_handle_.header().cwd.has_value() &&
      !write_handle_.header().cwd->empty()) {
    options_.workspace_root = *write_handle_.header().cwd;
  }
  // 恢复日志最后一次 workspace-root/change 的主机/目录选择（change_host 切主机不改 header.cwd），
  // 使重开进程或重新挂载后 resolve_world 仍解析到最后选中的执行主机世界；allowed 门禁仍在调用前校验。
  for (auto it = events_.rbegin(); it != events_.rend(); ++it) {
    if (it->type != "workspace-root/change" || !it->data.is_object()) continue;
    const auto hit = it->data.find("host");
    if (hit == it->data.end() || !hit->is_object()) continue;
    const std::string id = exec_host_policy::normalizeExecutionHostId(hit->value("id", std::string{}));
    std::string host_cwd = exec_host_policy::normalizeExecutionHostCwd(
        hit->value("cwd", std::string{}));
    if (!id.empty()) {
      if (host_cwd.empty() || host_cwd.front() != '/') host_cwd = "/" + host_cwd;
      options_.workspace_root = "ssh://" + id + (host_cwd == "/" ? std::string{} : host_cwd);
    }
    break;
  }
  // 按 SessionHeader + agent-preset/selected 折叠还原真实生效预设，绝不单读不可变首行头
  const auto init_preset_state = compat::resolveSessionPresetState(write_handle_.header(), events_);
  if (!init_preset_state.recorded_preset.empty()) {
    options_.preset = AgentPresetRegistry::normalizePresetId(init_preset_state.recorded_preset);
  } else {
    options_.preset = AgentPresetRegistry::normalizePresetId(options_.preset);
  }
  const bool pinned_never = options_.pin_approval_never;
  if (pinned_never) {
    options_.approval_policy = "never";
  }
  if (!options_.permission_preset.empty()) {
    options_.permission_preset = normalizePermissionPreset(options_.permission_preset);
    options_.sandbox_mode = sandboxModeForPermissionPreset(options_.permission_preset);
    if (!pinned_never) {
      options_.approval_policy = approvalPolicyForPermissionPreset(options_.permission_preset);
    }
  } else {
    options_.permission_preset =
        (options_.approval_policy == "auto") ? "auto" : std::string(sandboxModeName(options_.sandbox_mode));
  }
  std::optional<llm::ModelSelection> last_model_selection;
  std::optional<llm::ModelSelection> last_header_selection;
  for (auto& ev : events_) {
    if (compactEventForMemory(ev, false)) {
      events_compacted_ = true;
    }
    if (!ev.data.is_object()) continue;
    if (ev.type == "turn/start" && ev.data.contains("turn") && ev.data["turn"].is_number_integer()) {
      last_turn_ = std::max(last_turn_, ev.data["turn"].get<int>());
    } else if (ev.type == "request/header") {
      resumed_header_pending_ = true;
      if (auto route = extractRequestHeaderRoute(ev.data)) {
        const nlohmann::json* cfg = route->config;
        llm::ModelSelection hs = options_.selection;
        hs.provider = std::move(route->provider);
        hs.model = std::move(route->model);
        if (cfg->contains("reasoningEffort") && (*cfg)["reasoningEffort"].is_string()) {
          hs.reasoning_effort = (*cfg)["reasoningEffort"].get<std::string>();
        } else {
          hs.reasoning_effort = "off";
        }
        if (cfg->contains("maxTokens") && (*cfg)["maxTokens"].is_number_integer()) {
          hs.max_tokens = (*cfg)["maxTokens"].get<int>();
        }
        if (cfg->contains("temperature") && (*cfg)["temperature"].is_number()) {
          hs.temperature = (*cfg)["temperature"].get<double>();
        }
        last_header_selection = std::move(hs);
      }
    } else if (ev.type == "model/selection") {
      const std::string prov = llm::jsonStrOr(ev.data, "provider");
      const std::string mod = llm::jsonStrOr(ev.data, "model");
      if (!prov.empty() && !mod.empty()) {
        llm::ModelSelection ms = options_.selection;
        ms.provider = prov;
        ms.model = mod;
        if (ev.data.contains("reasoningEffort") && ev.data["reasoningEffort"].is_string()) {
          ms.reasoning_effort = ev.data["reasoningEffort"].get<std::string>();
        } else {
          ms.reasoning_effort.clear();
        }
        last_model_selection = std::move(ms);
      }
    } else if (ev.type == "plan/mode" && ev.data.contains("active") && ev.data["active"].is_boolean()) {
      const bool active = ev.data["active"].get<bool>();
      plan_mode_.store(active, std::memory_order_relaxed);
      if (active) {
        plan_entered_.store(true, std::memory_order_relaxed);
      }
    } else if (ev.type == "permission/preset" && ev.data.contains("preset") && ev.data["preset"].is_string()) {
      const std::string p = normalizePermissionPreset(ev.data["preset"].get<std::string>());
      options_.permission_preset = p;
      options_.sandbox_mode = sandboxModeForPermissionPreset(p);
      if (!pinned_never) {
        options_.approval_policy = approvalPolicyForPermissionPreset(p);
      }
    } else if (ev.type == "sandbox/mode" && ev.data.contains("mode") && ev.data["mode"].is_string()) {
      options_.sandbox_mode = parseSandboxMode(ev.data["mode"].get<std::string>());
      if (options_.permission_preset != "auto" || options_.sandbox_mode != SandboxMode::DangerFullAccess) {
        options_.permission_preset = std::string(sandboxModeName(options_.sandbox_mode));
      }
    } else if (ev.type == "approval/policy" && ev.data.contains("policy") && ev.data["policy"].is_string()) {
      const std::string pol = ev.data["policy"].get<std::string>();
      // 子智能体固定 never；auto 预设落盘 wire policy="ask" 但运行时保持 "auto"；danger-full-access 落盘与运行时统一为 "never"
      if (!pinned_never && !(options_.permission_preset == "auto" && pol == "ask")) {
        options_.approval_policy = (pol == "ask") ? "on-request" : pol;
      }
    }
  }
  // 按优先级 model/selection > request/header > options_.selection 恢复会话模型选择
  if (last_model_selection.has_value()) {
    options_.selection = *last_model_selection;
  } else if (last_header_selection.has_value()) {
    options_.selection = *last_header_selection;
  }
  if (options_.world) {
    options_.world->setSandboxMode(options_.sandbox_mode);
  }
  // 从持久化日志水合尚未认领的收件箱排队消息；冷重载时 goal_armed_ 保持 false，避免旧目标意外自启
  inbox_.hydrateFromEvents(events_);
  // 表面内容代次基线；请求头 series 判定以此为起点
  surface_content_generation_.store(RequestHeaderTracker::computeSurfaceGeneration(events_), std::memory_order_release);
  request_surface_generation_ = surface_content_generation_.load(std::memory_order_acquire);
  request_header_logged_ = false;
  // 崩溃遗留的未闭合轮次即将由 repair 以 interrupted 闭合：先按其投影结算 pending claim，再随 attach 恢复未打开 step 的消息
  if (findUnclosedTurn(events_).has_value()) {
    inbox_.markTurnEnded("interrupted");
  }
  if (auto rr = restoreInterruptedInboxClaims(); !rr) {
    DSH_LOG_ERROR("agent", "restore interrupted inbox claims failed: " + rr.error().message);
  }
  // 检查冷重载阶段是否跳过遥测或流式预裁剪导致 seq 断层/瘦身，确保全量快照读取时回源磁盘补齐
  compat::SessionSeq max_omitted_seq = 0;
  bool has_omitted = false;
  if (options_.pre_pruned_below_seq.has_value()) {
    max_omitted_seq = *options_.pre_pruned_below_seq;
    has_omitted = true;
  }
  compat::SessionSeq expected_seq = 0;
  for (const auto& ev : events_) {
    if (ev.seq > expected_seq) {
      max_omitted_seq = has_omitted ? std::max(max_omitted_seq, ev.seq - 1) : (ev.seq - 1);
      has_omitted = true;
    }
    if (ev.seq >= expected_seq) expected_seq = ev.seq + 1;
  }
  if (initial_next_seq_ > expected_seq) {
    max_omitted_seq = has_omitted ? std::max(max_omitted_seq, initial_next_seq_ - 1) : (initial_next_seq_ - 1);
    has_omitted = true;
  }
  // 裁剪已被 SurfaceReplace 遮蔽的历史大事件，保留活跃上下文与必要重放元数据
  compat::SessionSeq pruned_seq = 0;
  const bool pruned_shadowed = pruneShadowedHistoryEvents(events_, &pruned_seq);
  if (pruned_shadowed || has_omitted) {
    events_compacted_ = true;
    const compat::SessionSeq effective_pruned_seq =
        (pruned_shadowed && has_omitted) ? std::max(pruned_seq, max_omitted_seq)
                                         : (pruned_shadowed ? pruned_seq : max_omitted_seq);
    pruned_below_seq_.store(effective_pruned_seq, std::memory_order_release);
    events_pruned_.store(true, std::memory_order_release);
  }
  // 仅对裁剪后仍存活的大块可压缩 tool/result 正文做轻量 Zstd-1 压缩，避免冷加载阶段对已遮蔽历史做无用功
  for (auto& ev : events_) {
    if (compat::SessionStore::packToolResultContent(ev)) {
      events_compacted_ = true;
    }
  }
#if defined(_WIN32)
  if (initial_next_seq_ >= 128) _heapmin();
#endif
}

bool AgentLoop::hasRunningBackgroundSubagents() const {
  return withEventsRead([this](const std::vector<compat::SessionEvent>& evs) {
    return hasRunningBackgroundSubagent(evs, initial_next_seq_);
  });
}

SandboxMode AgentLoop::sandboxMode() const noexcept {
  std::scoped_lock lk(mu_);
  return options_.sandbox_mode;
}

std::string AgentLoop::approvalPolicy() const {
  std::scoped_lock lk(mu_);
  return options_.approval_policy;
}

std::string AgentLoop::currentEnvironmentId() const {
  std::string id;
  for (const auto& ev : eventsSnapshot()) {
    if (ev.type == "environment/change" && ev.data.is_object() && ev.data.contains("id") &&
        ev.data["id"].is_string() && !ev.data["id"].get_ref<const std::string&>().empty()) {
      id = ev.data["id"].get<std::string>();
    }
  }
  return id;
}

std::string AgentLoop::permissionPreset() const {
  std::scoped_lock lk(mu_);
  if (!options_.permission_preset.empty()) return options_.permission_preset;
  if (options_.approval_policy == "auto") return "auto";
  return std::string(sandboxModeName(options_.sandbox_mode));
}

void AgentLoop::setPlanMode(bool enabled) {
  if (enabled) {
    // 禁止 Plan 模式的预设（如 chat / minimal）直接返回，不置位 plan_entered_
    std::string preset_id;
    std::string model_id;
    {
      std::scoped_lock lk(mu_);
      options_.preset = AgentPresetRegistry::normalizePresetId(options_.preset);
      preset_id = options_.preset;
      model_id = options_.selection.model;
    }
    if (!AgentPresetRegistry::shared().resolveForSession(preset_id, model_id).allow_plan_mode) {
      return;
    }
    plan_entered_.store(true, std::memory_order_release);
  }
  if (status() == AgentStatus::Idle) {
    bool prev = false;
    {
      std::scoped_lock lk(mu_);
      pending_plan_intent_.reset();
      prev = plan_mode_.exchange(enabled, std::memory_order_acq_rel);
    }
    if (prev == enabled) return;
    const int64_t ts = nowMs();
    std::vector<compat::SessionEvent> batch;
    batch.push_back({"plan/mode", 0, ts, {{"active", enabled}}});
    // 已有对话历史的空闲会话切换时附带简短叙述通知，空会话仅落盘 plan/mode 控制事件
    const bool has_history = withEventsRead([](const std::vector<compat::SessionEvent>& evs) {
      return hasConversationHistory(evs);
    });
    if (has_history) {
      compat::SessionEvent notice_ev{"user/message", 0, ts, llm::messageToJson(buildPlanModeNoticeMessage(enabled))};
      notice_ev.surface_op = true;
      batch.push_back(std::move(notice_ev));
    }
    (void)appendEventBatch(std::move(batch));
    return;
  }
  // 运行中或维护态延迟至下一步 pre-step 边界提交，保护当前步前缀缓存与工具批次完整性
  std::scoped_lock lk(mu_);
  pending_plan_intent_ = std::make_pair(enabled, true);
}

void AgentLoop::flushPendingPlanIntentIfSafe() {
  {
    std::scoped_lock lk(mu_);
    if (!pending_plan_intent_.has_value()) return;
  }
  bool open_tool_batch = false;
  bool has_history = false;
  withEventsRead([&](const std::vector<compat::SessionEvent>& evs) {
    open_tool_batch = hasUnpairedToolCalls(evs);
    has_history = hasConversationHistory(evs);
  });
  // 存在未闭合工具调用批次时暂缓提交，避免破坏 tool_use/tool_result 邻接协议
  if (open_tool_batch) return;

  std::optional<std::pair<bool, bool>> intent;
  bool allow_plan = true;
  {
    std::scoped_lock lk(mu_);
    if (!pending_plan_intent_.has_value()) return;
    options_.preset = AgentPresetRegistry::normalizePresetId(options_.preset);
    const auto resolved = AgentPresetRegistry::shared().resolveForSession(options_.preset, options_.selection.model);
    allow_plan = resolved.allow_plan_mode;
    intent = pending_plan_intent_;
    pending_plan_intent_.reset();
  }
  const bool target_active = allow_plan ? intent->first : false;
  const bool narrate = allow_plan && intent->second;
  if (target_active) {
    plan_entered_.store(true, std::memory_order_release);
  }
  const bool prev_active = plan_mode_.exchange(target_active, std::memory_order_acq_rel);
  if (prev_active == target_active) return;

  const int64_t ts = nowMs();
  std::vector<compat::SessionEvent> batch;
  batch.push_back({"plan/mode", 0, ts, {{"active", target_active}}});
  if (narrate && has_history) {
    compat::SessionEvent notice_ev{"user/message", 0, ts, llm::messageToJson(buildPlanModeNoticeMessage(target_active))};
    notice_ev.surface_op = true;
    batch.push_back(std::move(notice_ev));
  }
  (void)appendEventBatch(std::move(batch));
}

void AgentLoop::setSessionLogUploadEnabled(bool enabled) {
  std::scoped_lock lk(mu_);
  options_.session_log_upload_enabled = enabled;
}

void AgentLoop::setSandboxMode(SandboxMode mode) {
  std::shared_ptr<IExecutionWorld> w;
  {
    std::scoped_lock lk(mu_);
    if (options_.sandbox_mode == mode) return;
    options_.sandbox_mode = mode;
    if (options_.permission_preset != "auto" || mode != SandboxMode::DangerFullAccess) {
      options_.permission_preset = std::string(sandboxModeName(mode));
    }
    w = options_.world;
  }
  if (w) w->setSandboxMode(mode);
  (void)appendEvent({"sandbox/mode", 0, nowMs(), {{"mode", std::string(sandboxModeName(mode))}}});
}

void AgentLoop::appendApprovalPolicyChangeNotice(std::vector<compat::SessionEvent>& batch,
                                                 std::string_view prev_policy,
                                                 std::string_view next_policy,
                                                 int64_t ts,
                                                 bool& defer_notice_to_next_step) {
  defer_notice_to_next_step = false;
  if (approvalPolicyNoticeLabel(prev_policy) == approvalPolicyNoticeLabel(next_policy)) {
    return;
  }
  bool has_history = false;
  bool open_tool_batch = false;
  withEventsRead([&](const std::vector<compat::SessionEvent>& evs) {
    has_history = hasConversationHistory(evs);
    open_tool_batch = hasUnpairedToolCalls(evs);
  });
  if (status() == AgentStatus::Idle && !has_history) {
    return;
  }
  if (open_tool_batch) {
    defer_notice_to_next_step = true;
    return;
  }
  compat::SessionEvent notice_ev{
      "user/message", 0, ts, llm::messageToJson(buildApprovalPolicyNoticeMessage(prev_policy, next_policy))};
  notice_ev.surface_op = true;
  batch.push_back(std::move(notice_ev));
}

void AgentLoop::setApprovalPolicy(std::string policy) {
  if (policy.empty()) policy = "on-request";
  std::string prev_policy;
  bool pinned_never = false;
  {
    std::scoped_lock lk(mu_);
    pinned_never = options_.pin_approval_never;
    if (pinned_never) {
      // 子代理或无头锁死审批策略为 never，绝不改写为 on-request/ask，也不注入策略变更假用户通知
      if (options_.approval_policy == "never") return;
      options_.approval_policy = "never";
    } else {
      if (options_.approval_policy == policy) return;
      prev_policy = options_.approval_policy;
      options_.approval_policy = policy;
      if (policy == "auto") {
        options_.permission_preset = "auto";
      } else if (options_.permission_preset == "auto") {
        options_.permission_preset = std::string(sandboxModeName(options_.sandbox_mode));
      }
    }
  }
  if (pinned_never) {
    (void)appendEvent({"approval/policy", 0, nowMs(), {{"policy", "never"}}});
    return;
  }
  // approval/policy 枚举仅允许 "ask" | "never"，避免 approvalState 投影校验失败
  const std::string wire_policy =
      (policy == "never" || policy == "danger-full-access") ? "never" : "ask";
  const int64_t ts = nowMs();
  std::vector<compat::SessionEvent> batch;
  batch.push_back({"approval/policy", 0, ts, {{"policy", wire_policy}}});

  bool defer_notice_to_next_step = false;
  appendApprovalPolicyChangeNotice(batch, prev_policy, policy, ts, defer_notice_to_next_step);
  (void)appendEventBatch(std::move(batch));
  if (defer_notice_to_next_step) {
    auto msg = buildApprovalPolicyNoticeMessage(prev_policy, policy);
    const std::string text = msg.content.empty() ? std::string{} : msg.content.front().text;
    (void)enqueueMessageWithSource(text, std::move(msg.source), InboxTarget::Inject);
  }
}

AgentLoop::~AgentLoop() {
  // Agent 销毁时释放其常驻 PTC 环境；仍由所属会话消费 state-lost 提示
  if (tools_ && !ptc_state_owner_.empty()) {
    if (auto rt = tools_->ptcRuntime(); rt) rt->releaseOwner(ptc_state_owner_);
  }
}

void AgentLoop::setPermissionPreset(std::string preset, bool force_persist) {
  const std::string norm = normalizePermissionPreset(preset);
  const SandboxMode target_sandbox = sandboxModeForPermissionPreset(norm);
  const std::string target_policy = approvalPolicyForPermissionPreset(norm);
  const std::string target_wire_policy = (norm == "danger-full-access") ? "never" : "ask";

  bool preset_changed = false;
  bool sandbox_changed = false;
  bool policy_changed = false;
  bool pinned_never = false;
  std::string prev_policy;
  std::string effective_policy = target_policy;
  std::string effective_wire_policy = target_wire_policy;
  std::shared_ptr<IExecutionWorld> w;
  {
    std::scoped_lock lk(mu_);
    prev_policy = options_.approval_policy;
    pinned_never = options_.pin_approval_never;
    if (pinned_never) {
      effective_policy = "never";
      effective_wire_policy = "never";
    }
    const std::string prev_preset =
        !options_.permission_preset.empty()
            ? options_.permission_preset
            : ((options_.approval_policy == "auto") ? "auto" : std::string(sandboxModeName(options_.sandbox_mode)));
    preset_changed = (prev_preset != norm);
    sandbox_changed = (options_.sandbox_mode != target_sandbox);
    policy_changed = pinned_never
                         ? (prev_policy != "never")
                         : ((options_.approval_policy != effective_policy) ||
                            (prev_preset == "danger-full-access") != (norm == "danger-full-access"));
    options_.permission_preset = norm;
    options_.sandbox_mode = target_sandbox;
    options_.approval_policy = effective_policy;
    w = options_.world;
  }
  if (w) w->setSandboxMode(target_sandbox);

  // 按顺序落盘 permission/preset + 实际变更的 sandbox/mode 与 approval/policy
  std::vector<compat::SessionEvent> batch;
  const int64_t ts = nowMs();
  if (force_persist || preset_changed) {
    batch.push_back({"permission/preset", 0, ts, {{"preset", norm}}});
  }
  if (force_persist || sandbox_changed) {
    batch.push_back({"sandbox/mode", 0, ts, {{"mode", std::string(sandboxModeName(target_sandbox))}}});
  }
  if (force_persist || policy_changed) {
    batch.push_back({"approval/policy", 0, ts, {{"policy", effective_wire_policy}}});
  }

  // pin_approval_never 会话审批语义恒定为 never，不注入策略语义变更假用户通知
  bool defer_notice_to_next_step = false;
  if (!pinned_never) {
    appendApprovalPolicyChangeNotice(batch, prev_policy, effective_policy, ts, defer_notice_to_next_step);
  }

  if (!batch.empty()) {
    (void)appendEventBatch(std::move(batch));
  }
  if (defer_notice_to_next_step) {
    auto msg = buildApprovalPolicyNoticeMessage(prev_policy, effective_policy);
    const std::string text = msg.content.empty() ? std::string{} : msg.content.front().text;
    (void)enqueueMessageWithSource(text, std::move(msg.source), InboxTarget::Inject);
  }
}

void AgentLoop::setPreset(std::string preset) {
  if (preset.empty()) preset = "standard";
  const auto pstate = withEventsRead([&](const std::vector<compat::SessionEvent>& evs) {
    return compat::resolveSessionPresetState(sessionHeader(), evs);
  });
  // 已记录或已锁定的会话严禁被重挂载参数覆盖，变更须通过 selectPresetForSession 落盘
  if (!pstate.recorded_preset.empty()) return;
  std::scoped_lock lk(mu_);
  options_.preset = AgentPresetRegistry::normalizePresetId(preset);
}

Result<bool> AgentLoop::selectPresetForSession(std::string preset) {
  const std::string norm = AgentPresetRegistry::normalizePresetId(preset);
  const auto pstate = withEventsRead([&](const std::vector<compat::SessionEvent>& evs) {
    return compat::resolveSessionPresetState(sessionHeader(), evs);
  });
  if (!pstate.selectable) {
    return false;
  }
  {
    std::scoped_lock lk(mu_);
    options_.preset = norm;
  }
  if (pstate.recorded_preset == norm) {
    return true;
  }
  auto r = appendDomainEvent("agent-preset/selected", {{"agentPreset", norm}});
  if (!r) return r.error();
  return true;
}

void AgentLoop::setInteractionGate(IUserInteractionGate* gate) {
  std::scoped_lock lk(mu_);
  options_.interaction_gate = gate;
}

void AgentLoop::setModelSelection(const llm::ModelSelection& sel) {
  bool changed = false;
  {
    std::scoped_lock lk(mu_);
    if (options_.selection.provider != sel.provider ||
        options_.selection.model != sel.model ||
        options_.selection.reasoning_effort != sel.reasoning_effort) {
      changed = true;
    }
    options_.selection = sel;
  }
  // 会话级模型选择持久化落盘：空思考强度显式写 null，杜绝切至无思考强度模型后残留旧值
  if (changed && !sel.provider.empty() && !sel.model.empty()) {
    nlohmann::json data = {
        {"provider", sel.provider},
        {"model", sel.model},
        {"reasoningEffort",
         sel.reasoning_effort.empty() ? nlohmann::json(nullptr) : nlohmann::json(sel.reasoning_effort)},
    };
    (void)appendEvent({"model/selection", 0, nowMs(), std::move(data)});
  }
}

Result<void> AgentLoop::setWorkspaceRoot(std::string workspace_root) {
  if (workspace_root.empty()) return Result<void>::success();
  std::string current_root;
  std::shared_ptr<IExecutionWorld> w;
  SessionWorldResolver resolver;
  std::function<std::optional<std::string>(std::string_view)> worktree_lookup;
  {
    std::scoped_lock lk(mu_);
    if (options_.workspace_root == workspace_root) return Result<void>::success();
    current_root = options_.workspace_root;
    w = options_.world;
    resolver = options_.world_resolver;
    worktree_lookup = options_.active_worktree_of_session;
  }
  if (resolver) {
    if (auto rw = resolver(sessionId(), workspace_root)) w = std::move(rw);
  }
  // 目标主机取解析后的远端世界；若世界仍被 worktree 绑定成本地，则以 ssh:// 工作区身份判定目标主机。
  std::string host_id;
  std::string host_root;
  if (w && w->isRemote()) {
    host_id = w->executionHostId();
    host_root = w->executionHostRoot();
  }
  if (host_id.empty()) {
    if (auto parsed = exec_host_policy::parseWorkspaceHost(workspace_root)) {
      host_id = parsed->first;
      host_root = parsed->second;
    }
  }
  std::vector<exec_host_policy::ExecHost> allowed;
  withEventsRead([&](const std::vector<compat::SessionEvent>& events) {
    allowed = exec_host_policy::allowedForSession(events, current_root);
  });
  if (!host_id.empty()) {
    if (exec_host_policy::isLocalAlias(host_id)) {
      return Error::make(ErrorDomain::Tool, "EXEC_HOST_ALIAS_CONFLICT",
                         exec_host_policy::aliasConflictMessage(host_id));
    }
    // worktree 拒绝先于 allowed 检查，与上游主机选择次序一致。
    if (worktree_lookup) {
      if (auto worktree = worktree_lookup(sessionId());
          worktree.has_value() && exec_host_policy::isWithinLocalPath(*worktree, current_root)) {
        return Error::make(ErrorDomain::Tool, "WORKTREE_HOST_UNSUPPORTED",
                           exec_host_policy::worktreeSwitchUnsupportedMessage(host_id, *worktree));
      }
    }
    if (!exec_host_policy::holdsMachine(allowed, std::string_view(host_id))) {
      return Error::make(ErrorDomain::Tool, "HOST_NOT_ALLOWED",
                         exec_host_policy::hostNotAllowedMessage(allowed, std::string_view(host_id)));
    }
  } else if (exec_host_policy::isDirectoryMove(current_root, workspace_root) &&
             !exec_host_policy::holdsMachine(allowed, std::nullopt)) {
    return Error::make(ErrorDomain::Tool, "HOST_NOT_ALLOWED",
                       exec_host_policy::localMoveNotAllowedMessage(allowed));
  }
  bool changed = false;
  {
    std::scoped_lock lk(mu_);
    if (options_.workspace_root != workspace_root) {
      options_.workspace_root = workspace_root;
      changed = true;
    }
  }
  // 切换工作目录/worktree 时落盘标准 workspace-root/change 事件（远端执行主机携带 host: { id, cwd }）。
  if (changed) {
    if (tools_) {
      if (auto rt = tools_->ptcRuntime(); rt) rt->releaseOwner(ptc_state_owner_);
    }
    nlohmann::json ev_data = {{"cwd", workspace_root}};
    if (!host_id.empty()) {
      ev_data["host"] = {{"id", host_id}, {"cwd", host_root}};
    }
    (void)appendDomainEvent("workspace-root/change", std::move(ev_data));
  }
  return Result<void>::success();
}

std::optional<std::string> AgentLoop::execHostDenial(std::optional<std::string_view> host_id) const {
  AgentOptions opts = options();
  std::vector<exec_host_policy::ExecHost> allowed;
  withEventsRead([&](const std::vector<compat::SessionEvent>& events) {
    allowed = exec_host_policy::allowedForSession(events, opts.workspace_root);
  });
  if (exec_host_policy::holdsMachine(allowed, host_id)) return std::nullopt;
  const std::string next = allowed.size() > 1 ? "Select one with change_host." : "";
  return exec_host_policy::hostNotAllowedMessage(allowed, host_id, next);
}

void AgentLoop::setListener(StreamListener listener) {
  std::scoped_lock lk(mu_);
  listener_ = std::move(listener);
}

uint64_t AgentLoop::subscribeStream(StreamListener listener) {
  if (!listener) return 0;
  std::scoped_lock lk(mu_);
  const uint64_t id = next_stream_sub_id_++;
  stream_subscribers_.emplace_back(id, std::move(listener));
  return id;
}

void AgentLoop::unsubscribeStream(uint64_t sub_id) {
  if (sub_id == 0) return;
  std::scoped_lock lk(mu_);
  std::erase_if(stream_subscribers_, [sub_id](const auto& kv) { return kv.first == sub_id; });
}

void AgentLoop::setApprovalCallback(ApprovalCallback cb) {
  std::scoped_lock lk(mu_);
  approval_cb_ = std::move(cb);
}

ApprovalCallback AgentLoop::approvalCallback() const {
  std::scoped_lock lk(mu_);
  return approval_cb_;
}

AgentOptions AgentLoop::options() const {
  std::scoped_lock lk(mu_);
  return options_;
}

SessionRef AgentLoop::makeSessionRef() const {
  std::string ws;
  {
    std::scoped_lock lk(mu_);
    ws = options_.workspace_root;
  }
  return SessionRef{write_handle_.header().id, std::move(ws), write_handle_.header().delegation_depth, planMode(),
                    write_handle_.header().origin.value_or(std::string{})};
}

Result<void> AgentLoop::runPendingTurns(std::stop_token external_stop) {
  Result<void> final_outcome = Result<void>::success();
  bool disposed = false;
  bool cancelled_any = false;
  {
    std::scoped_lock turn_lk(run_turn_mu_);
    // 显式 wake() 允许消费用户停止后保留的收件箱；被动续跑仍受 last_turn_cancelled_ 约束
    if (wake_latched_.exchange(false, std::memory_order_acq_rel)) {
      std::scoped_lock lk(cancel_mu_);
      last_turn_cancelled_.store(false, std::memory_order_release);
    }
    {
      // 入口前若已收到 cancel(..., keep_inbox=true)，直接遵守取消态不吞掉停止请求
      std::scoped_lock lk(cancel_mu_);
      if (last_turn_cancelled_.load(std::memory_order_acquire) || external_stop.stop_requested()) {
        return Result<void>::success();
      }
    }
    if (auto rec = recoverOrphanedTurnIfNeeded(); !rec) return rec.error();

    while (!external_stop.stop_requested()) {
      {
        std::scoped_lock lk(cancel_mu_);
        if (last_turn_cancelled_.load(std::memory_order_acquire) || external_stop.stop_requested()) {
          cancelled_any = true;
          break;
        }
        turn_stop_src_ = std::stop_source{};
        cancel_cause_ = {AgentCancelCause::Kind::User, {}};
      }
      std::stop_callback ext_cb(external_stop, [this]() {
        // stop_callback 可能在调用方持锁线程同步触发：keep_inbox=true 避免回调栈内同步写盘与广播
        cancel({AgentCancelCause::Kind::Disposed, "external stop"}, /*keep_inbox=*/true);
      });
      if (turn_stop_src_.stop_requested() || last_turn_cancelled_.load(std::memory_order_acquire)) {
        cancelled_any = true;
        break;
      }

      InboxClaimResult claimed;
      {
        std::scoped_lock lk(mu_);
        if (turn_stop_src_.stop_requested() || last_turn_cancelled_.load(std::memory_order_acquire)) {
          cancelled_any = true;
          break;
        }
        claimed = inbox_.claimNextTurnWithEvents(nowMs());
      }
      if (claimed.messages.empty()) break;

      setStatus(AgentStatus::Running);
      struct IdleGuard {
        AgentLoop* self;
        ~IdleGuard() {
          self->flushPendingPlanIntentIfSafe();
          self->setStatus(AgentStatus::Idle);
          if (self->bus_) {
            const SessionRef sref{self->write_handle_.header().id,
                                  self->write_handle_.header().cwd.value_or(""),
                                  self->write_handle_.header().delegation_depth, self->planMode()};
            self->bus_->publish(SessionEventNotice{
                sref, compat::SessionEvent{"agent/idle", 0, nowMs(), nlohmann::json::object()}});
          }
        }
      } idle_guard{this};
      auto res = runSingleTurn(std::move(claimed.messages), std::move(claimed.events), turn_stop_src_.get_token());
      {
        std::scoped_lock lk(cancel_mu_);
        disposed = (cancel_cause_.kind == AgentCancelCause::Kind::Disposed);
      }
      if (!res) {
        // 若失败发生在 turn/start 或 claim splice 落盘前，这里兜底把仍挂在内存认领中的消息归还队列
        (void)returnPendingInboxClaims();
        goal_armed_.store(false, std::memory_order_release);
        if (turn_stop_src_.stop_requested() || external_stop.stop_requested() ||
            res.error().domain == ErrorDomain::Cancelled) {
          cancelled_any = true;
          last_turn_cancelled_.store(true, std::memory_order_release);
        }
        final_outcome = res.error();
        break;
      }

      // 在判定 Goal 自动续航前先消费挂起 Plan 切换意图，避免误判 !planMode()
      flushPendingPlanIntentIfSafe();

      // 仅在当前进程显式武装 Goal、本轮自然结束、无排队提问且无活跃后台子代理时自动推进长程 Goal
      const bool cancelled = turn_stop_src_.stop_requested() || external_stop.stop_requested();
      const bool stopped = res.value() || cancelled;
      if (stopped) {
        goal_armed_.store(false, std::memory_order_release);
      }
      if (cancelled) {
        // 主动取消本轮后立刻退出调度循环，使 keep_inbox=true 保留的排队消息留在队列中而不自动拉起下一轮
        cancelled_any = true;
        last_turn_cancelled_.store(true, std::memory_order_release);
        break;
      } else if (!stopped && !planMode() && goal_armed_.load(std::memory_order_acquire)) {
        // 持 goal_mu_ 与并发 Goal 变更（pause/clear/edit）严格串行，防止 TOCTOU 重启已暂停目标或 revision 漂移
        std::scoped_lock glk(goal_mu_);
        if (turn_stop_src_.stop_requested() || external_stop.stop_requested() ||
            last_turn_cancelled_.load(std::memory_order_acquire) || !goal_armed_.load(std::memory_order_acquire)) {
          if (turn_stop_src_.stop_requested() || external_stop.stop_requested()) {
            cancelled_any = true;
            last_turn_cancelled_.store(true, std::memory_order_release);
          }
          break;
        }
        bool busy_or_queued = false;
        {
          std::scoped_lock lk(mu_);
          busy_or_queued = inbox_.hasNextTurnWork();
        }
        if (!busy_or_queued) {
          busy_or_queued = hasRunningBackgroundSubagents();
        }
        if (!busy_or_queued) {
          auto goal = withEventsRead([](const std::vector<compat::SessionEvent>& evs) {
            return reconstructActiveGoal(evs);
          });
          if (goal.has_value() && goal->status == "active" && goal->hasUnmetCriteria()) {
            const int64_t ts_ms = nowMs();
            if (goal->rounds_used >= goal->max_rounds) {
              // 达到最大轮次上限时写标准 goal/change(block, round-limit) 并解除自动推进
              goal->status = "blocked";
              goal->blocked_code = "round-limit";
              goal->blocked_message =
                  "Goal reached its configured limit of " + std::to_string(goal->max_rounds) + " rounds.";
              ++goal->revision;
              goal->updated_at_ms = std::max(goal->updated_at_ms, ts_ms);
              goal_armed_.store(false, std::memory_order_release);
              auto gr = appendEvent({"goal/change", 0, ts_ms, buildGoalChangeSnapshotData("block", *goal, ts_ms)});
              if (!gr) {
                final_outcome = gr.error();
                break;
              }
            } else {
              // 续航轮次直接由 user/message(source.kind=="goal") 推进，无需额外写 goal/change
              ++goal->rounds_used;
              nlohmann::json goal_src = {
                  {"kind", "goal"},
                  {"goalId", goal->id},
                  {"revision", goal->revision},
                  {"round", goal->rounds_used},
              };
              enqueueMessageWithSource(
                  buildGoalContinuationPrompt(*goal), std::move(goal_src), InboxTarget::NextTurn);
            }
          }
        }
      }
    }
  }
  if (!cancelled_any && !disposed && !external_stop.stop_requested() && bus_ &&
      status() == AgentStatus::Idle && hasPendingTurnWork()) {
    bus_->publish(SessionIdlePendingWorkNotice{sessionId()});
  }
  return final_outcome;
}

void AgentLoop::wake() noexcept {
  if (!hasPendingTurnWork()) return;
  {
    std::scoped_lock lk(cancel_mu_);
    if (cancel_cause_.kind == AgentCancelCause::Kind::Disposed) return;
  }
  wake_latched_.store(true, std::memory_order_release);
  // 唤醒按会话等待下一步输入的订阅者（如 wait_agent），确保锁存后能及时被调度方观察
  nudgeInboxSignals();
}

}  // namespace dsh::agent
