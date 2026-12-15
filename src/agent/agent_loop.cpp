#include "agent/agent_loop.h"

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

#if defined(_WIN32)
#  include <malloc.h>
#endif

namespace dsh::agent {

namespace {

int64_t nowMs() { return nowEpochMs(); }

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
      plan_mode_(options_.plan_mode) {
  if (options_.workspace_root.empty() && write_handle_.header().cwd.has_value() &&
      !write_handle_.header().cwd->empty()) {
    options_.workspace_root = *write_handle_.header().cwd;
  }
  // 对齐原版 agent-preset-registry/session.ts：按 SessionHeader + agent-preset/selected 折叠还原真实生效预设，绝不单读不可变首行头
  const auto init_preset_state = compat::resolveSessionPresetState(write_handle_.header(), events_);
  if (!init_preset_state.recorded_preset.empty()) {
    options_.preset = AgentPresetRegistry::normalizePresetId(init_preset_state.recorded_preset);
  } else {
    options_.preset = AgentPresetRegistry::normalizePresetId(options_.preset);
  }
  const bool pinned_never = (options_.approval_policy == "never");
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
  for (auto& ev : events_) {
    if (compactEventForMemory(ev, false)) {
      events_compacted_ = true;
    }
    if (!ev.data.is_object()) continue;
    if (ev.type == "turn/start" && ev.data.contains("turn") && ev.data["turn"].is_number_integer()) {
      last_turn_ = std::max(last_turn_, ev.data["turn"].get<int>());
    } else if (ev.type == "request/header") {
      resumed_header_pending_ = true;
    } else if (ev.type == "plan/mode" && ev.data.contains("active") && ev.data["active"].is_boolean()) {
      plan_mode_.store(ev.data["active"].get<bool>(), std::memory_order_relaxed);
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
      // 子智能体固定 never；交互式会话下原版 danger-full-access 写盘 "never"、常规模式写盘 "ask"（映射回运行时 "on-request"）
      if (!pinned_never &&
          !(options_.permission_preset == "auto" && pol == "ask") &&
          !(options_.permission_preset == "danger-full-access" && pol == "never")) {
        options_.approval_policy = (pol == "ask") ? "on-request" : pol;
      }
    }
  }
  if (options_.world) {
    options_.world->setSandboxMode(options_.sandbox_mode);
  }
  // 从持久化日志水合尚未认领的收件箱排队消息；冷重载时 goal_armed_ 保持 false，避免旧目标意外自启
  inbox_.hydrateFromEvents(events_);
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

std::string AgentLoop::permissionPreset() const {
  std::scoped_lock lk(mu_);
  if (!options_.permission_preset.empty()) return options_.permission_preset;
  if (options_.approval_policy == "auto") return "auto";
  return std::string(sandboxModeName(options_.sandbox_mode));
}

void AgentLoop::setPlanMode(bool enabled) {
  plan_mode_.store(enabled, std::memory_order_release);
  (void)appendEvent({"plan/mode", 0, nowMs(), {{"active", enabled}}});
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

void AgentLoop::setApprovalPolicy(std::string policy) {
  if (policy.empty()) policy = "on-request";
  {
    std::scoped_lock lk(mu_);
    if (options_.approval_policy == policy) return;
    options_.approval_policy = policy;
    if (policy == "auto") {
      options_.permission_preset = "auto";
    } else if (options_.permission_preset == "auto") {
      options_.permission_preset = std::string(sandboxModeName(options_.sandbox_mode));
    }
  }
  // 严格对齐原版 approval/policy 枚举（仅允许 "ask" | "never"），避免原版 approvalState 投影校验失败
  const std::string wire_policy =
      (policy == "never" || policy == "danger-full-access") ? "never" : "ask";
  (void)appendEvent({"approval/policy", 0, nowMs(), {{"policy", wire_policy}}});
}

void AgentLoop::setPermissionPreset(std::string preset, bool force_persist) {
  const std::string norm = normalizePermissionPreset(preset);
  const SandboxMode target_sandbox = sandboxModeForPermissionPreset(norm);
  const std::string target_policy = approvalPolicyForPermissionPreset(norm);
  const std::string target_wire_policy = (norm == "danger-full-access") ? "never" : "ask";

  bool preset_changed = false;
  bool sandbox_changed = false;
  bool policy_changed = false;
  std::shared_ptr<IExecutionWorld> w;
  {
    std::scoped_lock lk(mu_);
    const std::string prev_preset =
        !options_.permission_preset.empty()
            ? options_.permission_preset
            : ((options_.approval_policy == "auto") ? "auto" : std::string(sandboxModeName(options_.sandbox_mode)));
    preset_changed = (prev_preset != norm);
    sandbox_changed = (options_.sandbox_mode != target_sandbox);
    policy_changed = (options_.approval_policy != target_policy) ||
                     (prev_preset == "danger-full-access") != (norm == "danger-full-access");
    options_.permission_preset = norm;
    options_.sandbox_mode = target_sandbox;
    options_.approval_policy = target_policy;
    w = options_.world;
  }
  if (w) w->setSandboxMode(target_sandbox);

  // 对齐原版 permission-presets：按顺序落盘 permission/preset + 实际变更的 sandbox/mode 与 approval/policy
  std::vector<compat::SessionEvent> batch;
  const int64_t ts = nowMs();
  if (force_persist || preset_changed) {
    batch.push_back({"permission/preset", 0, ts, {{"preset", norm}}});
  }
  if (force_persist || sandbox_changed) {
    batch.push_back({"sandbox/mode", 0, ts, {{"mode", std::string(sandboxModeName(target_sandbox))}}});
  }
  if (force_persist || policy_changed) {
    batch.push_back({"approval/policy", 0, ts, {{"policy", target_wire_policy}}});
  }
  if (!batch.empty()) {
    (void)appendEventBatch(std::move(batch));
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
  std::scoped_lock lk(mu_);
  options_.selection = sel;
}

void AgentLoop::setWorkspaceRoot(std::string workspace_root) {
  bool changed = false;
  std::shared_ptr<IExecutionWorld> w;
  SessionWorldResolver resolver;
  {
    std::scoped_lock lk(mu_);
    if (!workspace_root.empty() && options_.workspace_root != workspace_root) {
      options_.workspace_root = workspace_root;
      changed = true;
    }
    w = options_.world;
    resolver = options_.world_resolver;
  }
  // 切换工作目录/worktree 时落盘标准 workspace-root/change 事件（远端执行主机携带 host: { id, cwd }）
  if (changed) {
    if (resolver) {
      if (auto rw = resolver(sessionId(), workspace_root)) w = std::move(rw);
    }
    nlohmann::json ev_data = {{"cwd", workspace_root}};
    if (w && w->isRemote()) {
      ev_data["host"] = {{"id", w->worldId()}, {"cwd", w->workspaceRoot()}};
    }
    (void)appendDomainEvent("workspace-root/change", std::move(ev_data));
  }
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

Result<compat::SessionSeq> AgentLoop::appendPluginEventWithSeq(std::string_view plugin_id,
                                                               std::string_view event_name,
                                                               nlohmann::json data) {
  if (plugin_id.empty() || event_name.empty()) {
    return Error::make(ErrorDomain::Internal, "INVALID_PLUGIN_EVENT", "plugin_id and event_name must be non-empty");
  }
  const std::string full_type = "plugin:" + std::string(plugin_id) + "/" + std::string(event_name);
  if (!compat::isCanonicalPluginRecordType(full_type)) {
    return Error::make(ErrorDomain::Internal, "INVALID_PLUGIN_EVENT",
                       "Non-canonical plugin event type: " + full_type);
  }
  compat::SessionEvent ev;
  // 严格对齐原版 PLUGIN_RECORD_TYPE 斜杠语法与 ignorable: true 契约
  ev.type = full_type;
  ev.time_ms = nowMs();
  ev.data = std::move(data);
  ev.ignorable = true;
  auto res = appendEventBatch({std::move(ev)});
  if (!res) return res.error();
  return res.value().empty() ? compat::SessionSeq{0} : res.value().front();
}

Result<void> AgentLoop::appendPluginEvent(std::string_view plugin_id,
                                          std::string_view event_name,
                                          nlohmann::json data) {
  auto r = appendPluginEventWithSeq(plugin_id, event_name, std::move(data));
  if (!r) return r.error();
  return Result<void>::success();
}

Result<compat::SessionSeq> AgentLoop::appendDomainEventWithSeq(std::string_view event_type, nlohmann::json data) {
  if (compat::isSurfaceEventType(event_type) ||
      (!compat::isKnownSessionEventType(event_type) && !compat::isCanonicalPluginRecordType(event_type))) {
    return Error::make(ErrorDomain::Internal, "INVALID_DOMAIN_EVENT",
                       "Unsupported non-surface domain event: " + std::string(event_type));
  }
  compat::SessionEvent ev;
  ev.type = std::string(event_type);
  ev.time_ms = nowMs();
  ev.data = std::move(data);
  if (!compat::isUpstreamKnownSessionEventType(event_type)) {
    ev.ignorable = true;
  }
  auto res = appendEventBatch({std::move(ev)});
  if (!res) return res.error();
  return res.value().empty() ? compat::SessionSeq{0} : res.value().front();
}

Result<void> AgentLoop::appendDomainEvent(std::string_view event_type, nlohmann::json data) {
  auto r = appendDomainEventWithSeq(event_type, std::move(data));
  if (!r) return r.error();
  return Result<void>::success();
}

Result<void> AgentLoop::appendTeamEvent(std::string_view event_type, nlohmann::json data) {
  if (event_type != "team/mode" && event_type != "team/task") {
    return Error::make(ErrorDomain::Internal, "INVALID_TEAM_EVENT",
                       "Unexpected team event type: " + std::string(event_type));
  }
  return appendDomainEvent(event_type, std::move(data));
}

Result<void> AgentLoop::updateSessionTitle(std::string title, std::string_view source_kind) {
  if (title.empty()) return Result<void>::success();
  nlohmann::json msg_seqs = nlohmann::json::array();
  if (source_kind != "user") {
    withEventsRead([&](const std::vector<compat::SessionEvent>& evs) {
      for (const auto& ev : evs) {
        if (ev.type == "user/message" && ev.data.is_object() &&
            ev.data.contains("source") && ev.data["source"].is_object() &&
            ev.data["source"].value("kind", std::string{}) == "user") {
          msg_seqs.push_back(ev.seq);
        }
      }
    });
    if (msg_seqs.empty()) return Result<void>::success();
  }

  nlohmann::json src_json = (source_kind == "user" || source_kind == "fallback")
                                ? nlohmann::json{{"kind", std::string(source_kind)}}
                                : nlohmann::json{{"kind", "provider"}, {"provider", std::string(source_kind)}};
  auto r = appendEvent({
      "session/title",
      0,
      nowMs(),
      {{"title", title}, {"messageSeqs", std::move(msg_seqs)}, {"source", std::move(src_json)}},
  });
  if (r && bus_) bus_->publish(SessionTitleUpdatedNotice{sessionId(), std::move(title)});
  return r;
}

Result<void> AgentLoop::recordMessageFeedback(std::string message_id,
                                              int rating,
                                              std::vector<std::string> categories,
                                              std::string note) {
  if (message_id.empty()) return Result<void>::success();
  auto fb_ev = withEventsRead([&](const std::vector<compat::SessionEvent>& evs) {
    return buildMessageFeedbackEvent(evs, sessionId(), std::move(message_id), rating, categories, note, nowMs());
  });
  return appendEvent(std::move(fb_ev));
}

std::string AgentLoop::enqueueMessage(std::string text,
                                      InboxTarget target,
                                      std::vector<llm::ContentBlock> extra_blocks) {
  nlohmann::json src = (target == InboxTarget::Steering)
                           ? nlohmann::json{{"kind", "steering"}}
                           : (target == InboxTarget::Inject ? nlohmann::json{{"kind", "injected-context"}}
                                                            : nlohmann::json{{"kind", "user"}});
  return enqueueMessageWithSource(std::move(text), std::move(src), target, std::move(extra_blocks));
}

std::string AgentLoop::enqueueMessageWithSource(std::string text,
                                                nlohmann::json source,
                                                InboxTarget target,
                                                std::vector<llm::ContentBlock> extra_blocks) {
  llm::Message msg;
  msg.id = "msg-" + crypto::randomUuidV4();
  msg.role = llm::Message::Role::User;
  msg.source = source.is_object() ? std::move(source) : nlohmann::json{{"kind", "user"}};
  if (!text.empty() || extra_blocks.empty()) {
    msg.content.push_back({llm::ContentBlock::Type::Text, std::move(text)});
  }
  for (auto& blk : extra_blocks) msg.content.push_back(std::move(blk));

  const std::string src_kind =
      msg.source.is_object() ? msg.source.value("kind", std::string{}) : std::string{};
  const bool is_background_auto_notice =
      (src_kind == "subagent-settled" || src_kind == "subagent-notification" || src_kind == "tool-job");

  const InboxQueueKind q = (target == InboxTarget::NextTurn) ? InboxQueueKind::NextTurn : InboxQueueKind::NextStep;
  std::pair<std::string, compat::SessionEvent> enq;
  {
    std::scoped_lock lk(mu_);
    enq = inbox_.enqueueWithEvent(std::move(msg), q, nowMs());
  }
  // 用户在运行中发来 Steering 插话时立即触发步内插话信号，唤醒 job_output / wait_agent 提前让出步边界
  if (target == InboxTarget::Steering && src_kind == "steering") {
    std::scoped_lock lk(cancel_mu_);
    step_steer_src_.request_stop();
  }
  // 空闲态下仅用户主动投递（或显式跟进）清除取消冻结标记；后台通知或静默 Inject 入队不强行重启已停止会话
  if (!is_background_auto_notice && target != InboxTarget::Inject &&
      status_.load(std::memory_order_acquire) == AgentStatus::Idle) {
    std::scoped_lock lk(cancel_mu_);
    last_turn_cancelled_.store(false, std::memory_order_release);
  }
  // 持久化 agent/inbox/spliced 审计事件，使排队消息在崩溃或重载后不丢失
  (void)appendEvent(std::move(enq.second));
  return enq.first;
}

Result<bool> AgentLoop::removeQueuedMessage(std::string_view message_id) {
  std::optional<compat::SessionEvent> spliced;
  {
    std::scoped_lock lk(mu_);
    spliced = inbox_.removeById(message_id, nowMs());
  }
  if (!spliced.has_value()) return false;
  auto r = appendEvent(std::move(*spliced));
  if (!r) return r.error();
  return true;
}

Result<bool> AgentLoop::replaceQueuedMessage(std::string_view message_id,
                                             std::string new_text,
                                             std::vector<llm::ContentBlock> extra_blocks) {
  llm::Message rep;
  rep.id = std::string(message_id);
  rep.role = llm::Message::Role::User;
  rep.source = {{"kind", "user"}};
  rep.content.push_back({llm::ContentBlock::Type::Text, std::move(new_text)});
  for (auto& blk : extra_blocks) rep.content.push_back(std::move(blk));

  std::optional<compat::SessionEvent> spliced;
  {
    std::scoped_lock lk(mu_);
    spliced = inbox_.replaceById(message_id, std::move(rep), nowMs());
  }
  if (!spliced.has_value()) return false;
  auto r = appendEvent(std::move(*spliced));
  if (!r) return r.error();
  return true;
}

void AgentLoop::cancel(AgentCancelCause cause, bool keep_inbox) {
  goal_armed_.store(false, std::memory_order_release);
  {
    // 在 cancel_mu_ 内同步置位 last_turn_cancelled_ 与 stop_source，避免与 runPendingTurns 重置竞态丢取消
    std::scoped_lock lk(cancel_mu_);
    last_turn_cancelled_.store(true, std::memory_order_release);
    cancel_cause_ = std::move(cause);
    turn_stop_src_.request_stop();
  }
  if (!keep_inbox) {
    std::vector<compat::SessionEvent> cleared;
    {
      std::scoped_lock lk(mu_);
      cleared = inbox_.clear(nowMs());
    }
    if (!cleared.empty()) {
      (void)appendEventBatch(std::move(cleared));
    }
  }
}

Result<std::vector<compat::SessionEvent>> AgentLoop::tryEventsSnapshot() const {
  return tryEventsSnapshotFromSeq(0);
}

std::vector<compat::SessionEvent> AgentLoop::eventsSnapshot() const {
  return eventsSnapshotFromSeq(0);
}

std::vector<llm::Message> AgentLoop::deriveMessagesSnapshot() const {
  return withEventsRead([](const std::vector<compat::SessionEvent>& evs) {
    return deriveMessages(evs);
  });
}

size_t AgentLoop::eventCount() const noexcept {
  return static_cast<size_t>(nextSeq());
}

compat::SessionSeq AgentLoop::nextSeq() const noexcept {
  std::scoped_lock lk(write_mu_);
  return write_handle_.nextSeq();
}

Result<std::vector<compat::SessionEvent>> AgentLoop::tryEventsSnapshotFromSeq(compat::SessionSeq min_seq) const {
  {
    // 在 events_mu_ 共享锁内检查裁剪水位，消除检查与切片读取之间的 TOCTOU 竞态
    std::shared_lock<std::shared_mutex> lk(events_mu_);
    if (!hasPrunedHistoryAt(min_seq)) {
      auto it = std::lower_bound(
          events_.begin(), events_.end(), min_seq,
          [](const compat::SessionEvent& ev, compat::SessionSeq target) { return ev.seq < target; });
      std::vector<compat::SessionEvent> out(it, events_.end());
      lk.unlock();
      for (auto& ev : out) {
        if (!compat::SessionStore::restoreToolResultContentInPlace(ev)) {
          return Error::make(ErrorDomain::Format, "SESSION_TOOL_UNPACK_FAILED",
                             "Failed to restore packed tool/result content at seq=" + std::to_string(ev.seq));
        }
      }
      return out;
    }
  }
  // 仅在 write_mu_ 锁内捕获已提交完整帧的稳定文件长度与截止 seq，随后在锁外流式只读该前缀边界，
  // 既彻底消除与并发追加的写锁竞争，又保证绝不会读到半帧、重复或跨代数据
  std::filesystem::path path;
  compat::SessionSeq committed_next_seq = 0;
  uint64_t committed_file_bytes = 0;
  bool have_boundary = false;
  {
    std::scoped_lock wlk(write_mu_);
    path = write_handle_.logPath();
    committed_next_seq = write_handle_.nextSeq();
    if (!path.empty()) {
      std::error_code ec;
      committed_file_bytes = std::filesystem::file_size(compat::toNativeLongPath(path), ec);
      have_boundary = !ec && committed_file_bytes > 0;
    }
  }
  if (min_seq >= committed_next_seq) {
    return std::vector<compat::SessionEvent>{};
  }
  if (!have_boundary) {
    DSH_LOG_ERROR("agent", "tryEventsSnapshotFromSeq failed: log file unavailable for pruned history min_seq=" +
                  std::to_string(min_seq));
    return Error::make(ErrorDomain::Io, "SESSION_SNAPSHOT_DISK_UNAVAILABLE",
                       "Session log file unavailable while reading pruned history");
  }
  std::vector<compat::SessionEvent> full;
  compat::SessionStore disk_store(path.parent_path().parent_path());
  bool parse_failed = false;
  bool reached_cutoff = false;
  auto scan = disk_store.scanSessionIndexed(
      path,
      [&](const compat::SessionEventEnvelope& env, std::string_view raw_line, uint32_t, int source_version) -> bool {
        if (env.seq >= committed_next_seq) {
          reached_cutoff = true;
          return false;
        }
        if (env.seq < min_seq) return true;
        auto parsed = compat::SessionStore::parseEventLine(raw_line, source_version);
        if (!parsed) {
          parse_failed = true;
          return false;
        }
        parsed.value().seq = env.seq;
        full.push_back(std::move(parsed.value()));
        return true;
      },
      committed_file_bytes);
  const size_t expected_count = static_cast<size_t>(committed_next_seq - min_seq);
  const bool scan_ok = scan || (reached_cutoff && scan.error().code == "SESSION_LOAD_SUPERSEDED");
  if (scan_ok && !parse_failed && full.size() == expected_count) {
    return full;
  }
  const std::string detail =
      "Incomplete disk snapshot: got=" + std::to_string(full.size()) + " expected=" + std::to_string(expected_count) +
      (parse_failed ? " (parse_failed)" : (!scan_ok ? (" (" + scan.error().code + ": " + scan.error().message + ")") : ""));
  DSH_LOG_ERROR("agent", "tryEventsSnapshotFromSeq " + detail);
  return Error::make(parse_failed ? ErrorDomain::Format : ErrorDomain::Io, "SESSION_SNAPSHOT_INCOMPLETE", detail);
}

std::vector<compat::SessionEvent> AgentLoop::eventsSnapshotFromSeq(compat::SessionSeq min_seq) const {
  auto res = tryEventsSnapshotFromSeq(min_seq);
  return res ? std::move(res.value()) : std::vector<compat::SessionEvent>{};
}

void AgentLoop::emit(StreamUpdate upd) {
  StreamListener legacy_cb;
  std::vector<StreamListener> subs;
  {
    std::scoped_lock lk(mu_);
    legacy_cb = listener_;
    subs.reserve(stream_subscribers_.size());
    for (const auto& [_, fn] : stream_subscribers_) {
      if (fn) subs.push_back(fn);
    }
  }
  upd.session_id = sessionId();
  if (legacy_cb) legacy_cb(upd);
  for (const auto& fn : subs) {
    fn(upd);
  }
}

void AgentLoop::setStatus(AgentStatus next) {
  if (status_.exchange(next, std::memory_order_seq_cst) != next) {
    StreamUpdate u;
    u.kind = StreamUpdate::Kind::StatusChanged;
    u.status = next;
    emit(std::move(u));
  }
}

Result<std::vector<compat::SessionSeq>> AgentLoop::appendEventBatch(std::vector<compat::SessionEvent> batch) {
  if (batch.empty()) return std::vector<compat::SessionSeq>{};
  std::vector<compat::SessionSeq> assigned;
  assigned.reserve(batch.size());
  std::string ws;
  {
    std::scoped_lock lk(mu_);
    ws = options_.workspace_root;
  }
  bool pruned_now = false;
  {
    // write_mu_ 独立串行化写盘与内存追加顺序，绝不嵌套 mu_，消除锁反转与阻塞配置读取
    std::scoped_lock wlk(write_mu_);
    compat::SessionSeq seq = write_handle_.nextSeq();
    std::optional<compat::SessionSeq> batch_header_seq;
    bool has_replace = false;
    for (auto& ev : batch) {
      ev.seq = seq++;
      if (ev.type == "request/header") {
        batch_header_seq = ev.seq;
      } else if (ev.type == "developer/message" && batch_header_seq.has_value() &&
                 ev.data.is_object() && ev.data.contains("headerSeq")) {
        // 原子绑定同批次 request/header 的真实落盘 seq，消除并发追加导致的 headerSeq 竞态漂移
        ev.data["headerSeq"] = *batch_header_seq;
      }
      if (!compat::isUpstreamKnownSessionEventType(ev.type)) {
        ev.ignorable = true;
      }
      if (std::holds_alternative<compat::SurfaceReplace>(ev.surface_op)) {
        has_replace = true;
      }
      assigned.push_back(ev.seq);
    }
    // 先将完整未裁剪事件持久化落盘，再向内存 events_ 写入精简副本，保证磁盘原始记录 100% 无损
    auto res = write_handle_.appendEvents(batch);
    if (!res) return res.error();

    std::vector<compat::SessionEvent> memory_events;
    memory_events.reserve(batch.size());
    bool batch_compacted = false;
    for (const auto& ev : batch) {
      compat::SessionEvent mem_ev = ev;
      if (compactEventForMemory(mem_ev, false)) {
        batch_compacted = true;
      }
      if (compat::SessionStore::packToolResultContent(mem_ev)) {
        batch_compacted = true;
      }
      memory_events.push_back(std::move(mem_ev));
    }

    std::unique_lock<std::shared_mutex> ev_lk(events_mu_);
    if (batch_compacted) events_compacted_ = true;
    for (auto& mem_ev : memory_events) {
      // 实时跟踪本进程生命周期内创建或变更的 Goal 武装态
      if ((mem_ev.type == "goal/update" || mem_ev.type == "goal/change") && mem_ev.data.is_object()) {
        if (mem_ev.data.value("operation", std::string{}) == "clear") {
          goal_armed_.store(false, std::memory_order_release);
        } else {
          const auto& payload =
              (mem_ev.data.contains("goal") && mem_ev.data["goal"].is_object()) ? mem_ev.data["goal"] : mem_ev.data;
          const std::string st = payload.value("status", payload.value("phase", std::string{}));
          goal_armed_.store(st == "active", std::memory_order_release);
        }
      }
      events_.push_back(std::move(mem_ev));
    }
    if (has_replace) {
      // 提交 SurfaceReplace（如工具剪枝或上下文压缩）后立即回收被遮蔽的历史事件，防止长对话内存持续上涨
      compat::SessionSeq pruned_seq = pruned_below_seq_.load(std::memory_order_relaxed);
      if (pruneShadowedHistoryEvents(events_, &pruned_seq)) {
        events_compacted_ = true;
        pruned_below_seq_.store(pruned_seq, std::memory_order_release);
        events_pruned_.store(true, std::memory_order_release);
        pruned_now = true;
      }
    }
  }
#if defined(_WIN32)
  if (pruned_now) _heapmin();
#endif

  const SessionRef sref{write_handle_.header().id, std::move(ws), write_handle_.header().delegation_depth, planMode()};
  for (auto& ev : batch) {
    if (bus_) bus_->publish(SessionEventNotice{sref, ev});
    StreamUpdate upd;
    upd.kind = StreamUpdate::Kind::EventAppended;
    upd.event = std::move(ev);
    emit(std::move(upd));
  }
  return assigned;
}

Result<void> AgentLoop::appendEvent(compat::SessionEvent ev) {
  auto r = appendEventBatch({std::move(ev)});
  if (!r) return r.error();
  return Result<void>::success();
}

Result<void> AgentLoop::recoverOrphanedTurnIfNeeded() {
  auto closers = withEventsRead([](const std::vector<compat::SessionEvent>& evs) {
    return computeInterruptedTurnClosers(evs, 0, nowMs());
  });
  if (closers.empty()) return Result<void>::success();
  DSH_LOG_WARN("agent", "Recovering interrupted V4 turn in session=" + sessionId());
  auto r = appendEventBatch(std::move(closers));
  if (!r) return r.error();
  return Result<void>::success();
}

Result<bool> AgentLoop::mutateGoalEvent(
    const std::function<std::optional<std::pair<int64_t, nlohmann::json>>(
        const std::optional<GoalRecord>& cur)>& builder) {
  std::scoped_lock glk(goal_mu_);
  const auto cur = withEventsRead([](const std::vector<compat::SessionEvent>& evs) {
    return reconstructActiveGoal(evs);
  });
  auto built = builder(cur);
  if (!built.has_value()) return false;
  auto wr = appendEvent({"goal/change", 0, built->first, std::move(built->second)});
  if (!wr) return wr.error();
  return true;
}

Result<void> AgentLoop::compactHistory(std::string_view summary_markdown, std::stop_token external_stop) {
  std::unique_lock turn_lk(run_turn_mu_, std::try_to_lock);
  if (!turn_lk.owns_lock() || status() == AgentStatus::Running) {
    return Error::make(ErrorDomain::Internal, "AGENT_BUSY", "Cannot compact while agent turn is running");
  }
  // 压缩入口在 cancel_mu_ 下重置上次取消标记，避免历史轮曾被中断导致压缩期间排队的新提问被跳过滞留
  {
    std::scoped_lock lk(cancel_mu_);
    last_turn_cancelled_.store(false, std::memory_order_release);
    turn_stop_src_ = std::stop_source{};
    cancel_cause_ = {AgentCancelCause::Kind::User, {}};
  }
  std::stop_callback ext_cb(external_stop, [this]() {
    std::scoped_lock lk(cancel_mu_);
    turn_stop_src_.request_stop();
  });
  setStatus(AgentStatus::Maintenance);
  struct StatusReset {
    AgentLoop* self;
    ~StatusReset() { self->setStatus(AgentStatus::Idle); }
  } reset{this};

  const AgentOptions opts = options();
  if (!summary_markdown.empty()) {
    auto evs = withEventsRead([&](const auto& snap) {
      return buildCompactionEvents(snap, summary_markdown, 0, nowMs(), 4, std::nullopt);
    });
    if (evs.empty()) return Result<void>::success();
    if (auto r = appendEventBatch(std::move(evs)); !r) return r.error();
    std::scoped_lock lk(mu_);
    resumed_header_pending_ = true;
    return Result<void>::success();
  }
  const auto prev_tools = withEventsRead([](const auto& snap) {
    return RequestHeaderTracker(snap).previousHeaderTools();
  });
  // 对齐原版 compactNow：手动 /compact 使用 retain=0 强制执行一次有效压缩
  auto tx = executeLlmCompactionTransaction(
      0, opts.selection, prev_tools, std::nullopt, opts.context_gov.summary_max_tokens, turn_stop_src_.get_token());
  if (!tx) {
    if (turn_stop_src_.stop_requested() || external_stop.stop_requested() ||
        tx.error().domain == ErrorDomain::Cancelled) {
      last_turn_cancelled_.store(true, std::memory_order_release);
    }
    return tx.error();
  }
  return Result<void>::success();
}

bool AgentLoop::hasPendingTurnWork() const {
  std::scoped_lock lk(mu_);
  return inbox_.hasNextTurnWork();
}

bool AgentLoop::isActivelyRunning() const {
  return status_.load(std::memory_order_seq_cst) != AgentStatus::Idle ||
         (!last_turn_cancelled_.load(std::memory_order_acquire) && hasPendingTurnWork());
}

std::vector<PendingInboxItem> AgentLoop::pendingInboxSnapshot() const {
  std::vector<PendingInboxItem> out;
  auto extractText = [](const llm::Message& msg) {
    std::string text;
    for (const auto& blk : msg.content) {
      if (blk.type == llm::ContentBlock::Type::Text && !blk.text.empty()) {
        if (!text.empty()) text.push_back('\n');
        text.append(blk.text);
      }
    }
    return text;
  };
  std::scoped_lock lk(mu_);
  for (const auto& msg : inbox_.nextStepQueue()) {
    const std::string kind = msg.source.is_object() ? msg.source.value("kind", std::string{}) : std::string{};
    if (kind != "steering") continue;
    out.push_back({msg.id, extractText(msg), true});
  }
  for (const auto& msg : inbox_.nextTurnQueue()) {
    const std::string kind = msg.source.is_object() ? msg.source.value("kind", std::string{}) : std::string{};
    if (kind != "user" && !kind.empty()) continue;
    out.push_back({msg.id, extractText(msg), false});
  }
  return out;
}

Result<void> AgentLoop::runPendingTurns(std::stop_token external_stop) {
  Result<void> final_outcome = Result<void>::success();
  bool disposed = false;
  bool cancelled_any = false;
  {
    std::scoped_lock turn_lk(run_turn_mu_);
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
        goal_armed_.store(false, std::memory_order_release);
        if (turn_stop_src_.stop_requested() || external_stop.stop_requested() ||
            res.error().domain == ErrorDomain::Cancelled) {
          cancelled_any = true;
          last_turn_cancelled_.store(true, std::memory_order_release);
        }
        final_outcome = res.error();
        break;
      }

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
              // 对齐原版 goal-round-driver：达到最大轮次上限时写标准 goal/change(block) 并解除自动推进
              goal->status = "blocked";
              goal->blocked_code = "max-goal-rounds";
              goal->progress_note =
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
              // 对齐原版 fold.ts：续航轮次直接由 user/message(source.kind=="goal") 推进，无需额外写 goal/change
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

struct AgentLoop::StepLlmOutcome {
  llm::AssistantStreamAccumulator acc;
  std::string recorded_prefix_digest;
  bool aborted = false;
  std::optional<Error> error;
};

struct AgentLoop::StepRuntimeBundle {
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

Result<bool> AgentLoop::executeLlmCompactionTransaction(int64_t retain_tok,
                                                        const llm::ModelSelection& comp_sel,
                                                        const std::vector<llm::ToolSchema>& comp_tools,
                                                        std::optional<int> open_turn,
                                                        int summary_max_tokens,
                                                        std::stop_token stop) {
  auto snap = withEventsRead([](const auto& events) { return events; });
  auto span = findBalancedCompactionSpan(snap, retain_tok);
  if (!span.has_value()) return false;

  const std::string cid = "cmp-" + crypto::randomUuidV4();
  const nlohmann::json turn_val = open_turn.has_value() ? nlohmann::json(*open_turn) : nlohmann::json(nullptr);
  if (auto sr = appendEvent({"compaction/start", 0, nowMs(), {{"compactionId", cid}, {"turn", turn_val}}}); !sr) {
    return sr.error();
  }
  // now_ms=0 令 runStreamingLlmCompaction 在流式摘要完成后实时打时间戳，准确记录压缩耗时
  auto comp_res = runStreamingLlmCompaction(
      snap, *span, providers_, comp_sel, comp_tools, attachments_.get(),
      0, 0, open_turn, std::nullopt, summary_max_tokens,
      stop, sessionId(), cid, /*emit_start_event=*/false);
  snap.clear();
  snap.shrink_to_fit();
  if (!comp_res) {
    (void)appendEvent({"compaction/end",
                       0,
                       nowMs(),
                       {{"compactionId", cid}, {"turn", turn_val}, {"error", comp_res.error().message}}});
    return comp_res.error();
  }
  if (auto cr = appendEventBatch(std::move(comp_res.value())); !cr) return cr.error();
  // 压缩提交后重置基线头标记，确保下一步显式写入新纪元 request/header
  {
    std::scoped_lock lk(mu_);
    resumed_header_pending_ = true;
  }
  return true;
}

Result<bool> AgentLoop::runCompactionPass(const StepRuntimeBundle& ctx,
                                          int64_t retain_tok,
                                          const llm::ModelSelection& comp_sel,
                                          const std::vector<llm::ToolSchema>& comp_tools,
                                          bool reconcile_after,
                                          std::stop_token turn_stop) {
  if (ctx.preset.id != "minimal") {
    ContextGovConfig prune_cfg = ctx.opts.context_gov;
    prune_cfg.retain_recent_tokens = retain_tok;
    auto prunes = withEventsRead([&](const std::vector<compat::SessionEvent>& evs) {
      return buildToolResultPruneEvents(evs, 0, nowMs(), prune_cfg);
    });
    if (!prunes.empty()) {
      if (auto pr = appendEventBatch(std::move(prunes)); !pr) return pr.error();
    }
  }
  const bool comp_supports_images = modelSupportsImages(providers_, comp_sel);
  auto measureCurrentTokens = [&]() {
    return withEventsRead([&](const std::vector<compat::SessionEvent>& evs) {
      return measureConversationTokens(evs, comp_tools, comp_supports_images).total_tokens;
    });
  };
  if (retain_tok > 0 && measureCurrentTokens() <= ctx.compact_trigger) {
    return true;
  }
  // 对齐原版 compaction-basic：常规压力压缩按 compaction_retries 最多尝试 1+retries 次
  const int max_attempts = (retain_tok > 0) ? (1 + std::max(0, ctx.opts.context_gov.compaction_retries)) : 1;
  bool compacted_any = false;
  for (int attempt = 0; attempt < max_attempts; ++attempt) {
    auto tx = executeLlmCompactionTransaction(
        retain_tok, comp_sel, comp_tools, ctx.turn, ctx.opts.context_gov.summary_max_tokens, turn_stop);
    if (!tx) {
      if (tx.error().domain == ErrorDomain::Io || tx.error().domain == ErrorDomain::LockContention) {
        return tx.error();
      }
      DSH_LOG_WARN("agent", "Compaction skipped due to summarizer failure: " + tx.error().message);
      break;
    }
    if (!tx.value()) break;
    compacted_any = true;
    if (retain_tok <= 0 || measureCurrentTokens() <= ctx.compact_trigger) {
      break;
    }
  }
  if (!compacted_any) return false;
  if (reconcile_after) {
    auto restore_evs = withEventsRead([&](const std::vector<compat::SessionEvent>& evs) {
      return buildStepReconcileBatch(evs, ctx.sp_in, ctx.boot, ctx.preset,
                                     ctx.dsh_home, ctx.ws_opt, ctx.all_skills, ctx.boot_extra_emitted,
                                     ctx.turn, ctx.step, nowMs());
    });
    if (!restore_evs.empty()) {
      if (auto rr = appendEventBatch(std::move(restore_evs)); !rr) return rr.error();
    }
    if (auto hr = reconcileStepRequestHeader(ctx); !hr) return hr.error();
  }
  return true;
}

Result<void> AgentLoop::reconcileStepRequestHeader(const StepRuntimeBundle& ctx) {
  compat::SessionSeq peek_seq = 0;
  {
    std::scoped_lock lk(write_mu_);
    peek_seq = write_handle_.nextSeq();
  }
  auto hdr_evs = ctx.header_tracker.reconcile(
      ctx.step_ctx.selection, ctx.step_ctx.tool_schemas, ctx.ctx_win,
      resumed_header_pending_, peek_seq, ctx.turn, ctx.step, nowMs());
  if (!hdr_evs.empty()) {
    if (auto r = appendEventBatch(std::move(hdr_evs)); !r) return r.error();
  }
  return Result<void>::success();
}

Result<AgentLoop::StepLlmOutcome> AgentLoop::executeStepLlmWithRetry(
    const StepRuntimeBundle& ctx,
    const std::shared_ptr<llm::ILlmProvider>& provider,
    std::stop_token turn_stop) {
  StepLlmOutcome out;
  int retry_attempt = 0;
  int overflow_recoveries = 0;
  const std::string step_retry_id = crypto::randomUuidV4();
  const llm::RetryPolicy retry_policy = provider->retryPolicy();
  const auto mdef =
      providers_ ? providers_->findModelDefinition(ctx.step_ctx.selection.provider, ctx.step_ctx.selection.model)
                 : std::nullopt;
  const ToolUpdateMode tool_update_mode =
      resolveToolUpdateMode(provider.get(), mdef ? &(*mdef) : nullptr, ctx.step_ctx.selection);

  while (true) {
    out.acc = llm::AssistantStreamAccumulator{};
    out.recorded_prefix_digest.clear();

    llm::GenerateRequest req;
    req.selection = ctx.step_ctx.selection;
    req.disable_internal_retry = true;
    std::optional<compat::DeepSeekSessionLogSlice> log_slice;
    std::optional<int64_t> disk_after;
    // 对齐原版 session-log-deepseek 域名门控：仅向官方 DeepSeek 推理端点按需上传会话日志切片
    const bool upload_session_log =
        ctx.opts.session_log_upload_enabled && provider && provider->supportsDeepSeekSessionLogUpload();
    compat::WireExecutionFacts exec_facts;
    if (upload_session_log) {
      exec_facts.sandbox_mode = std::string(sandboxModeName(ctx.opts.sandbox_mode));
      if (ctx.opts.world) {
        const auto wf = ctx.opts.world->executionFacts();
        exec_facts.shell_impl = wf.shell_impl;
        exec_facts.shell_version = wf.shell_version;
        exec_facts.sandbox_runner = wf.sandbox_runner;
        exec_facts.sandbox_enforcement = wf.sandbox_enforcement;
      }
    }
    // 在共享锁内只投影有效消息；上传所需的原始日志在锁外读取。
    const compat::SessionSeq latest_next_seq = nextSeq();
    uint64_t effective_inherited_count = ctx.opts.inherited_event_count;
    Result<std::vector<llm::Message>> derived_msgs = std::vector<llm::Message>{};
    withEventsRead([&](const std::vector<compat::SessionEvent>& evs) {
      derived_msgs = tryDeriveMessages(evs);
      if (!derived_msgs) return;
      req.tools = ctx.header_tracker.projectWireTools(evs, ctx.step_ctx.tool_schemas, tool_update_mode);
      if (upload_session_log) {
        if (sessionHeader().is_seeded && effective_inherited_count == 0) {
          std::optional<uint64_t> last_inh;
          std::optional<uint64_t> last_any;
          for (const auto& ev : evs) {
            if (ev.type != "session/end-seed") continue;
            last_any = ev.seq;
            if (ev.data.is_object() && ev.data.value("inherited", false)) last_inh = ev.seq;
          }
          if (last_inh.has_value()) effective_inherited_count = *last_inh;
          else if (last_any.has_value()) effective_inherited_count = *last_any;
        }
        if (events_compacted_) {
          const int64_t after_seq = compat::computeDeepSeekAcceptedThroughSeq(sessionHeader(), evs);
          // 仅当内存曾实际发生过 stream/历史裁剪或跳过遥测事件时，才检测待上传区间是否需回读磁盘无损日志
          uint64_t expected_seq = static_cast<uint64_t>(after_seq + 1);
          if (hasPrunedHistoryAt(expected_seq)) {
            disk_after = after_seq;
          } else {
            for (const auto& ev : evs) {
              if (static_cast<int64_t>(ev.seq) <= after_seq) continue;
              if (ev.seq != expected_seq || !ev.packed_tool_content.empty() ||
                  (ev.type == "assistant/message" && ev.data.is_object() && !ev.data.contains("stream"))) {
                disk_after = after_seq;
                break;
              }
              ++expected_seq;
            }
            // 若尾段遥测事件在关闭上传期间被跳过，开启上传后需通过 nextSeq 校验触发磁盘补扫
            if (!disk_after && expected_seq < latest_next_seq) {
              disk_after = after_seq;
            }
          }
        }
        if (!disk_after) {
          log_slice = compat::buildDeepSeekSessionLogSlice(
              sessionHeader(), evs, effective_inherited_count, 8u * 1024u * 1024u, exec_facts);
        }
      }
    });
    if (!derived_msgs) {
      return derived_msgs.error();
    }
    req.messages = std::move(derived_msgs.value());
    if (disk_after) {
      // 流式扫描原始日志，避免为单次增量上传重新构造整个会话的 JSON 树。
      log_slice = compat::readDeepSeekSessionLogSlice(sessionHeader(), logPath(), *disk_after,
          effective_inherited_count, 8u * 1024u * 1024u, exec_facts);
    }
    if (attachments_ && (!providers_ || !providers_->hasAttachmentStore())) {
      hydrateMessageAttachments(req.messages, *attachments_);
    }
    for (const auto& rem : ctx.step_ctx.tail_reminders) {
      if (rem.empty()) continue;
      llm::Message rm;
      rm.role = llm::Message::Role::User;
      rm.content.push_back({llm::ContentBlock::Type::Text, "<system-reminder>\n" + rem + "\n</system-reminder>"});
      req.messages.push_back(std::move(rm));
    }
    req.on_prefix_digest = [&](std::string digest) { out.recorded_prefix_digest = std::move(digest); };
    req.deepseek_ext.user_id = compat::resolveOrCreateHarnessUserId(ctx.dsh_home);
    req.deepseek_ext.session_id = sessionId();
    if (sessionHeader().origin.has_value() && *sessionHeader().origin == "subagent") {
      req.deepseek_ext.session_type = "subagent";
      if (sessionHeader().parent_session.has_value()) {
        req.deepseek_ext.parent_session_id = *sessionHeader().parent_session;
      }
    }
    if (log_slice.has_value()) {
      const compat::SessionSeq accepted_seq = log_slice->through_seq;
      req.deepseek_ext.session_log_payload = std::move(log_slice->payload);
      req.deepseek_ext.on_delivery_accepted = [this, accepted_seq]() {
        (void)appendDomainEvent("session-log-deepseek/delivery-accepted",
                                {{"sessionId", sessionId()},
                                 {"sessionFormatVersion", sessionHeader().version},
                                 {"throughSeq", accepted_seq}});
      };
    }

    auto llm_res = provider->generateStream(
        req,
        [&](const llm::StreamChunk& chunk) {
          out.acc.push(chunk);
          if (chunk.kind == llm::StreamChunk::Kind::TextDelta ||
              chunk.kind == llm::StreamChunk::Kind::ReasoningDelta) {
            StreamUpdate u;
            u.kind = (chunk.kind == llm::StreamChunk::Kind::TextDelta)
                         ? StreamUpdate::Kind::TextDelta
                         : StreamUpdate::Kind::ReasoningDelta;
            u.turn = ctx.turn;
            u.step = ctx.step;
            u.text = chunk.text;
            emit(std::move(u));
          }
        },
        turn_stop);

    if (turn_stop.stop_requested() || (!llm_res && llm_res.error().domain == ErrorDomain::Cancelled)) {
      out.aborted = true;
      return out;
    }
    if (llm_res) return out;

    const Error err = llm_res.error();
    if (auto ar = appendEvent({"assistant/attempt", 0, nowMs(),
                               {{"turn", ctx.turn}, {"step", ctx.step}, {"stream", out.acc.compactRecordsJson()}}});
        !ar) {
      return ar.error();
    }

    if (isContextOverflowError(err) && overflow_recoveries < 2) {
      ++overflow_recoveries;
      const auto& prev_tools = ctx.header_tracker.previousHeaderTools();
      const auto& comp_tools = prev_tools.empty() ? ctx.step_ctx.tool_schemas : prev_tools;
      auto cr = runCompactionPass(ctx, 0, ctx.step_ctx.selection, comp_tools, true, turn_stop);
      if (!cr) return cr.error();
      if (cr.value()) {
        continue;
      }
    }

    if (isImageOffloadError(err)) {
      auto off_ev = withEventsRead([&](const std::vector<compat::SessionEvent>& evs) {
        return buildBatchImageOffloadEvent(evs, err, nowMs());
      });
      if (off_ev) {
        if (auto or_res = appendEvent(std::move(*off_ev)); !or_res) return or_res.error();
        continue;
      }
    }

    const bool unbounded_retry = (retry_policy.mode == "always");
    const int64_t server_retry_after = err.retry_after_ms.value_or(0);
    const bool retry_after_too_long =
        (!unbounded_retry && server_retry_after > 0 && server_retry_after > retry_policy.max_delay_ms);
    if (!retry_after_too_long && retry_policy.shouldRetry(err.code, err.retryable) &&
        (unbounded_retry || retry_attempt < retry_policy.max_retries)) {
      const int64_t raw_delay =
          server_retry_after > 0 ? server_retry_after : retry_policy.computeDelayMs(retry_attempt);
      const int64_t delay_ms = applyRetryJitter(raw_delay, retry_policy.jitter_ratio);
      ++retry_attempt;
      if (auto r1 = appendEvent(buildLlmRetryEvent(
              ctx.turn, ctx.step, step_retry_id, ctx.step_ctx.selection.provider,
              unbounded_retry ? "always" : "normal", "default", retry_attempt,
              unbounded_retry ? std::nullopt : std::optional<int>(retry_policy.max_retries),
              delay_ms, err, nowMs()));
          !r1) {
        return r1.error();
      }
      sleepInterruptibly(delay_ms, turn_stop);
      if (turn_stop.stop_requested()) {
        out.aborted = true;
        return out;
      }
      if (auto r2 = appendEvent(buildLlmRetryStartedEvent(
              ctx.turn, ctx.step, step_retry_id, retry_attempt, nowMs()));
          !r2) {
        return r2.error();
      }
      continue;
    }

    out.error = err;
    return out;
  }
}

Result<bool> AgentLoop::runSingleTurn(std::vector<llm::Message> claimed_inputs,
                                      std::vector<compat::SessionEvent> claim_splices,
                                      std::stop_token turn_stop) {
  const int turn = ++last_turn_;

  // 未记录预设的会话在首轮开始前补记 agent-preset/selected，确保重放与回溯走同一组合
  {
    std::string cur_preset_id;
    {
      std::scoped_lock lk(mu_);
      options_.preset = AgentPresetRegistry::normalizePresetId(options_.preset);
      cur_preset_id = options_.preset;
    }
    const auto pstate = withEventsRead([&](const std::vector<compat::SessionEvent>& evs) {
      return compat::resolveSessionPresetState(sessionHeader(), evs);
    });
    if (pstate.recorded_preset.empty() && !cur_preset_id.empty()) {
      if (auto pr = appendDomainEvent("agent-preset/selected", {{"agentPreset", cur_preset_id}}); !pr) {
        return pr.error();
      }
    }
  }

  if (auto r = appendEvent({"turn/start", 0, nowMs(), {{"turn", turn}}}); !r) return r.error();
  // 对齐原版 agent-loop 时序：在 turn/start 之后、step/start 之前持久化本轮认领的 inbox splice
  if (!claim_splices.empty()) {
    if (auto r = appendEventBatch(std::move(claim_splices)); !r) return r.error();
  }

  // 回合级本地 Git 变更追踪（单条 git 命令 3s 硬超时，绝不阻塞工具调用）
  TurnWorkspaceChangesTracker ws_changes(options().workspace_root);
  ws_changes.captureBaseline(turn_stop);

  bool turn_closed_cleanly = false;
  struct OpenTurnStepGuard {
    AgentLoop* self;
    bool* closed_flag;
    ~OpenTurnStepGuard() {
      if (!*closed_flag) {
        auto closers = self->withEventsRead([](const std::vector<compat::SessionEvent>& evs) {
          return computeInterruptedTurnClosers(evs, 0, nowMs());
        });
        if (!closers.empty()) (void)self->appendEventBatch(std::move(closers));
      }
    }
  } turn_guard{this, &turn_closed_cleanly};

  RequestHeaderTracker header_tracker = withEventsRead([](const std::vector<compat::SessionEvent>& evs) {
    return RequestHeaderTracker(evs);
  });

  std::vector<llm::Message> pending_user_msgs = std::move(claimed_inputs);
  std::string end_kind = "completed";
  std::optional<Error> end_error;
  bool concluded_by_tool = false;
  bool boot_extra_emitted = (initial_next_seq_ > 0);
  auto emitStepEnd = [&](int s) { return appendEvent({"step/end", 0, nowMs(), {{"turn", turn}, {"step", s}}}); };

  // 0 表示对齐原版不设硬步数上限；正整数表示显式步数限制
  const int max_steps = options().max_steps_per_turn;
  for (int step = 1;; ++step) {
    if (max_steps > 0 && step > max_steps) {
      end_kind = "blocked";
      break;
    }
    if (turn_stop.stop_requested()) {
      end_kind = "aborted";
      break;
    }

    ResolvedSessionPreset resolved_preset;
    AgentOptions opts_snap;
    {
      std::scoped_lock lk(mu_);
      options_.preset = AgentPresetRegistry::normalizePresetId(options_.preset);
      resolved_preset = AgentPresetRegistry::shared().resolveForSession(options_.preset, options_.selection.model);
      if (!resolved_preset.allow_plan_mode && plan_mode_.load(std::memory_order_relaxed)) {
        plan_mode_.store(false, std::memory_order_release);
      }
      opts_snap = options_;
    }

    ScopedToolFilter merged_filter = mergeToolFilters(resolved_preset.tool_filter, opts_snap.tool_filter);

    SessionBootstrapContext boot{makeSessionRef(), resolved_preset.load_agents_md, resolved_preset.load_skills, {}, {}, turn, step, {}};
    if (bus_) bus_->runWaterfall<SessionBootstrapContext>(boot, [](SessionBootstrapContext&) {});
    // 插件声明遮蔽的工具（如 Timeline 开启 replace_todo 时遮蔽 todo_write）统一并入 merged_filter，同时覆盖标准模式与 PTC SDK
    for (const auto& mt : boot.masked_tools) merged_filter.deny.insert(mt);
    if (!resolved_preset.load_agents_md) boot.enable_default_agents_md = false;
    if (!resolved_preset.load_skills) boot.enable_default_skills = false;

    const auto dsh_home = compat::resolveDshHome();
    std::optional<std::filesystem::path> ws_opt;
    if (!boot.session.workspace_uri.empty() && boot.session.workspace_uri.find("://") == std::string::npos) {
      std::filesystem::path ws_path(utf::utf8ToWide(boot.session.workspace_uri));
      std::error_code ec;
      if (std::filesystem::exists(ws_path, ec)) ws_opt = std::move(ws_path);
    }

    bool is_remote_host = false;
    {
      auto cur_world = opts_snap.world_resolver
                           ? opts_snap.world_resolver(boot.session.session_id, boot.session.workspace_uri)
                           : opts_snap.world;
      is_remote_host = (cur_world && cur_world->isRemote());
    }
    const SkillQueryContext skill_qctx{boot.session.delegation_depth, is_remote_host, boot.session.session_id};
    const DynamicSkillRegistry* dyn_skills = tools_ ? tools_->dynamicSkills().get() : nullptr;
    auto all_skills = collectStepActiveSkills(boot, resolved_preset, dsh_home, ws_opt, dyn_skills, skill_qctx);
    if (!boot.enable_default_skills || all_skills.empty()) merged_filter.deny.insert("skill");

    const bool cur_team_mode =
        (resolved_preset.id != "minimal" && tools_) ? tools_->isTeamModeEnabled(sessionId()) : false;
    std::unordered_set<std::string> loaded_skills;
    std::unordered_set<std::string> loaded_mcp_tools;
    withEventsRead([&](const std::vector<compat::SessionEvent>& evs) {
      loaded_skills = collectLoadedSkillsFromEvents(evs, resolved_preset.execution_mode == ToolExecutionMode::Ptc);
      loaded_mcp_tools = collectLoadedMcpToolsFromEvents(evs);
    });
    for (const auto& pm : pending_user_msgs) {
      if (pm.source.is_object()) {
        const std::string sk_kind = pm.source.value("kind", "");
        if (sk_kind == "skill" || sk_kind == "skill-invocation") {
          const std::string sk_name = pm.source.value("name", "");
          if (!sk_name.empty()) loaded_skills.insert(sk_name);
        }
      }
    }

    StepPrepareContext step_ctx{boot.session, turn, step, opts_snap.selection, {}, {}};
    ToolActivationContext act_ctx{resolved_preset.id,
                                  step_ctx.session.delegation_depth,
                                  step_ctx.session.plan_mode,
                                  modelSupportsImages(providers_, step_ctx.selection),
                                  cur_team_mode,
                                  std::move(loaded_skills),
                                  step_ctx.session.session_id,
                                  std::move(loaded_mcp_tools)};
    step_ctx.tool_schemas = (resolved_preset.execution_mode == ToolExecutionMode::Ptc)
                                ? std::vector<llm::ToolSchema>{PtcToolExecutor::runCodeSchema()}
                                : (tools_ ? tools_->schemasFor(act_ctx, &merged_filter) : std::vector<llm::ToolSchema>{});
    if (resolved_preset.execution_mode == ToolExecutionMode::Ptc && tools_) {
      if (auto ptc_rt = tools_->ptcRuntime(); ptc_rt && ptc_rt->consumeStateLost(sessionId())) {
        step_ctx.tail_reminders.push_back(
            "This session has a fresh persistent TypeScript PTC environment for `run_code`. "
            "Recreate variables, functions, and object handles before using them. "
            "Check files and completed external actions before repeating work.");
      }
    }
    if (bus_) bus_->runWaterfall<StepPrepareContext>(step_ctx, [](StepPrepareContext&) {});

    const llm::ModelSelection& sel = step_ctx.selection;
    auto provider = providers_ ? providers_->find(sel.provider) : nullptr;
    if (!provider) {
      end_kind = "error";
      end_error = Error::make(ErrorDomain::Llm, "UNKNOWN_PROVIDER", "Provider route not registered: " + sel.provider);
      break;
    }

    std::vector<PromptSectionSpec> boot_sys_sections;
    std::vector<RuntimeContextEntry> boot_rt_entries;
    for (const auto& bi : boot.extra_items) {
      if (bi.content.empty()) continue;
      if (bi.target == SessionBootstrapItem::Target::SystemPrompt) {
        PromptSectionSpec sec;
        sec.name = bi.name.empty() ? bi.kind : bi.name;
        sec.order = bi.order;
        sec.text = bi.content;
        sec.interpolate = false;
        if (bi.kind == "mcp-instructions" && sec.name.starts_with("mcp:") &&
            sec.name.find(':', 4) == std::string::npos) {
          sec.retirement_notice = "The earlier instructions supplied by MCP server \"" +
                                  sec.name.substr(4) + "\" no longer apply.";
        } else if (sec.name == "sidechat:policy") {
          sec.retirement_notice =
              "The earlier side-conversation read-only default no longer applies; "
              "handle requests under this session's normal permissions and instructions.";
        }
        boot_sys_sections.push_back(std::move(sec));
      } else if (bi.target == SessionBootstrapItem::Target::RuntimeContext) {
        boot_rt_entries.push_back({
            bi.name.empty() ? bi.kind : bi.name,
            bi.order,
            bi.content,
            bi.required,
        });
      }
    }

    const SystemPromptAssemblyInput sp_in{resolved_preset,
                                          opts_snap.system_prompt,
                                          sel,
                                          act_ctx,
                                          merged_filter,
                                          tools_.get(),
                                          opts_snap.workspace_root,
                                          opts_snap.sandbox_mode,
                                          opts_snap.approval_policy,
                                          act_ctx.delegation_depth,
                                          opts_snap.subagent_role,
                                          std::move(boot_sys_sections),
                                          std::move(boot_rt_entries)};

    int64_t ctx_win = provider->info().default_context_window;
    if (auto mdef = providers_->findModelDefinition(sel.provider, sel.model); mdef && mdef->context_window > 0) {
      ctx_win = mdef->context_window;
    }
    const int64_t compact_trigger = computeAutoCompactTrigger(
        ctx_win,
        sel.max_tokens > 0 ? sel.max_tokens : 8192,
        opts_snap.context_gov.auto_compact_trigger_tokens,
        opts_snap.context_gov.headroom_tokens);

    const StepRuntimeBundle step_bundle{
        turn, step, ctx_win, compact_trigger, opts_snap, resolved_preset, boot,
        dsh_home, ws_opt, all_skills, sp_in, step_ctx, header_tracker, boot_extra_emitted};

    // 对齐原版 agent/pre-step：在写入 step/start 与新 user/message 之前执行压力压缩与切小窗模型预压缩
    {
      const auto& prev_tools = header_tracker.previousHeaderTools();
      const auto& comp_tools = prev_tools.empty() ? step_ctx.tool_schemas : prev_tools;
      const bool supports_images = act_ctx.model_supports_images;
      int64_t pending_toks = 0;
      for (const auto& pm : pending_user_msgs) pending_toks += llm::estimateMessageTokens(pm, supports_images);
      const int64_t pre_total =
          withEventsRead([&](const std::vector<compat::SessionEvent>& evs) {
            return measureConversationTokens(evs, comp_tools, supports_images).total_tokens;
          }) +
          pending_toks;
      if (compact_trigger > 0 && pre_total > compact_trigger) {
        const int64_t scaled_retain = computeScaledRetainTokens(
            ctx_win, sel.max_tokens, compact_trigger, opts_snap.context_gov.retain_recent_tokens);
        // 若正从更大窗口模型切换到更小窗口模型，使用上一个应答模型完成预压缩以命中其热缓存并避免新模型爆窗
        const bool shrinking_window =
            header_tracker.previousSelection().has_value() &&
            header_tracker.previousContextWindow() > ctx_win;
        const llm::ModelSelection& comp_sel = shrinking_window ? *header_tracker.previousSelection() : sel;
        auto cr = runCompactionPass(step_bundle, scaled_retain, comp_sel, comp_tools, false, turn_stop);
        if (!cr) return cr.error();
      }
    }

    const int64_t step_ts = nowMs();
    std::vector<compat::SessionEvent> admit_batch;
    admit_batch.push_back({"step/start", 0, step_ts, {{"turn", turn}, {"step", step}}});
    for (auto& ce : withEventsRead([&](const std::vector<compat::SessionEvent>& evs) {
           return buildStepReconcileBatch(evs, sp_in, boot, resolved_preset,
                                          dsh_home, ws_opt, all_skills, boot_extra_emitted,
                                          turn, step, step_ts);
         })) {
      admit_batch.push_back(std::move(ce));
    }

    // 有界 Todo 提醒：若存在未完成 todo 且距上次写入/提醒已满 64 步，则注入带 source.kind="todo-reminder" 的提醒消息
    // PTC 模式下 step_ctx.tool_schemas 仅含 run_code，需检查内核可见工具集以决定是否激活提醒
    const auto ptc_todo_schemas = (resolved_preset.execution_mode == ToolExecutionMode::Ptc && tools_)
                                      ? tools_->schemasFor(act_ctx, &merged_filter)
                                      : std::vector<llm::ToolSchema>{};
    const auto& todo_check_schemas = (resolved_preset.execution_mode == ToolExecutionMode::Ptc)
                                         ? ptc_todo_schemas
                                         : step_ctx.tool_schemas;
    if (auto todo_rem = withEventsRead([&](const std::vector<compat::SessionEvent>& evs) {
          return buildTodoReminderIfDue(evs, todo_check_schemas);
        });
        todo_rem.has_value()) {
      pending_user_msgs.push_back(std::move(*todo_rem));
    }
    for (auto& im : step_ctx.injected_user_messages) {
      pending_user_msgs.push_back(std::move(im));
    }

    // 对齐原版 @deepseek-ai/dsh-latest-reminder：聊天模式在包含真实人类输入的步骤末尾追加日期/星期/平台/语种快照
    if (resolved_preset.enable_latest_reminder) {
      const bool has_human_input = std::any_of(
          pending_user_msgs.begin(), pending_user_msgs.end(),
          [](const llm::Message& m) { return isHumanUserMessage(m); });
      if (has_human_input) {
        pending_user_msgs.push_back(buildLatestReminderMessage(step_ts, opts_snap.ui_locale));
      }
    }

    std::vector<size_t> human_batch_indices;
    for (auto& um : pending_user_msgs) {
      if (um.id.empty()) um.id = "msg-" + crypto::randomUuidV4();
      if (um.source.is_object() && um.source.value("kind", std::string{}) == "user") {
        human_batch_indices.push_back(admit_batch.size());
        // 仅当真实人类新消息到达时重置重复工具检测计数（跨非人类续跑保留连续计数）
        repeat_reminder_.reset();
      }
      compat::SessionEvent ue{"user/message", 0, step_ts, llm::messageToJson(um)};
      ue.surface_op = true;
      admit_batch.push_back(std::move(ue));
    }
    pending_user_msgs.clear();

    auto admitted_seqs = appendEventBatch(std::move(admit_batch));
    if (!admitted_seqs) return admitted_seqs.error();

    if (turn == 1 && step == 1 && !human_batch_indices.empty()) {
      nlohmann::json user_seqs = nlohmann::json::array();
      for (size_t idx : human_batch_indices) user_seqs.push_back(admitted_seqs.value()[idx]);
      const std::string fallback_title = withEventsRead([](const std::vector<compat::SessionEvent>& evs) {
        return extractSessionTitle(evs, 48);
      });
      auto tr = appendEvent({"session/title",
                             0,
                             nowMs(),
                             {{"title", fallback_title},
                              {"messageSeqs", std::move(user_seqs)},
                              {"source", {{"kind", "fallback"}}}}});
      if (!tr) return tr.error();
    }

    if (auto hr = reconcileStepRequestHeader(step_bundle); !hr) return hr.error();

    auto llm_out_res = executeStepLlmWithRetry(step_bundle, provider, turn_stop);
    if (!llm_out_res) return llm_out_res.error();
    auto& llm_out = llm_out_res.value();

    if (llm_out.aborted) {
      (void)appendEvent(buildAbortedAssistantEvent(llm_out.acc, sel, turn, step, nowMs()));
      (void)emitStepEnd(step);
      end_kind = "aborted";
      break;
    }

    if (llm_out.error.has_value()) {
      end_kind = "error";
      end_error = std::move(llm_out.error);
      (void)emitStepEnd(step);
      break;
    }

    const auto& acc = llm_out.acc;
    const auto& recorded_prefix_digest = llm_out.recorded_prefix_digest;

    const bool hit_max_tok = (acc.finishReason() == "max_tokens" || acc.finishReason() == "length");
    auto blocks = acc.assembledBlocks();
    // 对齐原版 agent.ts：命中 max_tokens 时丢弃可能截断的未完整工具调用，严禁执行半截参数
    if (hit_max_tok) {
      std::erase_if(blocks, [](const llm::ContentBlock& b) {
        return b.type == llm::ContentBlock::Type::ToolCall;
      });
    }

    llm::Message assist_msg;
    assist_msg.role = llm::Message::Role::Assistant;
    assist_msg.source = {{"kind", "model"}, {"provider", sel.provider}, {"model", sel.model}};
    if (!recorded_prefix_digest.empty()) {
      assist_msg.source["prefixDigest"] = recorded_prefix_digest;
    }
    assist_msg.content = blocks;
    if (!assist_msg.content.empty()) {
      compat::SessionEvent am{"assistant/message", 0, nowMs(),
                              {{"turn", turn},
                               {"step", step},
                               {"message", llm::messageToJson(assist_msg)},
                               {"stream", acc.compactRecordsJson()}}};
      am.surface_op = true;
      if (acc.usage().has_value()) am.data["usage"] = llm::usageToJson(*acc.usage());
      if (auto r = appendEvent(std::move(am)); !r) return r.error();
    } else if (hit_max_tok) {
      if (auto r = appendEvent({"assistant/attempt", 0, nowMs(),
                                {{"turn", turn}, {"step", step}, {"stream", acc.compactRecordsJson()}}});
          !r) {
        return r.error();
      }
    }

    if (hit_max_tok) {
      goal_armed_.store(false, std::memory_order_release);
      if (auto sr = emitStepEnd(step); !sr) return sr.error();
      end_kind = "max-tokens";
      break;
    }

    std::vector<llm::ContentBlock> tool_calls;
    for (const auto& b : blocks) {
      if (b.type == llm::ContentBlock::Type::ToolCall) tool_calls.push_back(b);
    }

    if (tool_calls.empty()) {
      const bool can_continue_step = (max_steps <= 0 || step < max_steps);
      if (!turn_stop.stop_requested() && can_continue_step) {
        InboxClaimResult step_claim;
        {
          std::scoped_lock lk(mu_);
          step_claim = inbox_.claimNextStepWithEvents(nowMs());
        }
        if (!step_claim.events.empty()) {
          if (auto sr = appendEventBatch(std::move(step_claim.events)); !sr) return sr.error();
        }
        pending_user_msgs = std::move(step_claim.messages);
        if (pending_user_msgs.empty() && bus_) {
          TurnStoppingContext stop_ctx{step_ctx.session, turn, step, acc.finishReason(), {}};
          bus_->runWaterfall<TurnStoppingContext>(stop_ctx, [](TurnStoppingContext&) {});
          for (auto& cm : stop_ctx.continuation_messages) {
            if (cm.id.empty()) cm.id = "msg-" + crypto::randomUuidV4();
            if (!cm.source.is_object()) cm.source = {{"kind", "injected-context"}};
            pending_user_msgs.push_back(std::move(cm));
          }
        }
      }
      if (auto sr = emitStepEnd(step); !sr) return sr.error();
      if (!pending_user_msgs.empty()) continue;
      end_kind = "completed";
      break;
    }

    ApprovalCallback approve_copy;
    SessionWorldResolver w_resolver;
    std::shared_ptr<IExecutionWorld> w_fixed;
    {
      std::scoped_lock lk(mu_);
      approve_copy = approval_cb_;
      w_resolver = options_.world_resolver;
      w_fixed = options_.world;
    }

    const SessionRef sref = makeSessionRef();
    const auto ptc_rt = tools_ ? tools_->ptcRuntime() : nullptr;
    BatchExecutionEnv batch_env;
    batch_env.session = sref;
    batch_env.preset = act_ctx.preset;
    batch_env.execution_mode = resolved_preset.execution_mode;
    batch_env.tool_filter = merged_filter;
    batch_env.turn = turn;
    batch_env.step = step;
    batch_env.model_supports_images = act_ctx.model_supports_images;
    batch_env.team_mode = act_ctx.team_mode;
    batch_env.loaded_skills = act_ctx.loaded_skills;
    batch_env.loaded_mcp_tools = act_ctx.loaded_mcp_tools;
    batch_env.sandbox_mode = opts_snap.sandbox_mode;
    batch_env.approval_policy = opts_snap.approval_policy;
    batch_env.dsh_home = dsh_home;
    bool has_pending_user_steer = false;
    {
      std::scoped_lock lk(mu_);
      for (const auto& m : inbox_.nextStepQueue()) {
        if (m.source.is_object() && m.source.value("kind", std::string{}) == "steering") {
          has_pending_user_steer = true;
          break;
        }
      }
    }
    std::stop_token step_steer_tok;
    {
      std::scoped_lock lk(cancel_mu_);
      step_steer_src_ = std::stop_source{};
      if (has_pending_user_steer) step_steer_src_.request_stop();
      step_steer_tok = step_steer_src_.get_token();
    }

    batch_env.context_gov = opts_snap.context_gov;
    batch_env.turn_stop = turn_stop;
    batch_env.steer_stop = std::move(step_steer_tok);
    batch_env.tools = tools_.get();
    batch_env.ptc_runtime = ptc_rt.get();
    batch_env.bus = bus_.get();
    batch_env.attachments = attachments_;
    batch_env.repeat_reminder = &repeat_reminder_;
    batch_env.interaction = opts_snap.interaction_gate;
    batch_env.approval_cb = std::move(approve_copy);
    batch_env.resolve_world = [w_resolver, w_fixed, sref]() -> std::shared_ptr<IExecutionWorld> {
      return w_resolver ? w_resolver(sref.session_id, sref.workspace_uri) : w_fixed;
    };
    batch_env.append_event = [this](compat::SessionEvent ev) -> Result<compat::SessionSeq> {
      auto r = appendEventBatch({std::move(ev)});
      if (!r) return r.error();
      return r.value().front();
    };
    batch_env.emit_stream = [this](const StreamUpdate& u) { emit(u); };

    auto batch_res = executeToolBatch(tool_calls, batch_env);
    if (!batch_res) return batch_res.error();
    if (batch_res.value().aborted) end_kind = "aborted";
    if (batch_res.value().conclude_turn) concluded_by_tool = true;

    // 对齐原版 agent.ts：先认领持久化 next-step 收件箱并落盘 claim splice，再追加工具延迟上下文直接进入下一步
    if (!turn_stop.stop_requested() && !concluded_by_tool && end_kind != "aborted") {
      InboxClaimResult step_claim;
      {
        std::scoped_lock lk(mu_);
        step_claim = inbox_.claimNextStepWithEvents(nowMs());
      }
      if (!step_claim.events.empty()) {
        if (auto sr = appendEventBatch(std::move(step_claim.events)); !sr) return sr.error();
      }
      pending_user_msgs = std::move(step_claim.messages);
      for (auto& dm : batch_res.value().deferred_messages) {
        if (dm.id.empty()) dm.id = "msg-" + crypto::randomUuidV4();
        dm.role = llm::Message::Role::User;
        if (!dm.source.is_object()) dm.source = {{"kind", "injected-context"}};
        pending_user_msgs.push_back(std::move(dm));
      }
    }
    if (auto sr = emitStepEnd(step); !sr) return sr.error();
    if (end_kind == "aborted" || concluded_by_tool) break;
  }

  AgentCancelCause end_cancel;
  {
    std::scoped_lock lk(cancel_mu_);
    end_cancel = cancel_cause_;
  }
  if (auto ch_ev = ws_changes.buildTurnChangesEvent(turn, nowMs(), turn_stop); ch_ev.has_value()) {
    (void)appendEvent(std::move(*ch_ev));
  }

  nlohmann::json reason_obj = buildTurnEndReasonJson(end_kind, end_cancel, end_error);

  if (auto r = appendEvent({"turn/end", 0, nowMs(), {{"turn", turn}, {"reason", std::move(reason_obj)}}}); !r) {
    return r.error();
  }
  turn_closed_cleanly = true;

  StreamUpdate done_u;
  done_u.kind = StreamUpdate::Kind::TurnEnded;
  done_u.turn = turn;
  done_u.text = end_kind;
  done_u.error = end_error;
  emit(std::move(done_u));

  if (end_error.has_value()) return *end_error;
  return concluded_by_tool;
}

}  // namespace dsh::agent
