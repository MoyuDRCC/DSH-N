#include "agent/agent_loop.h"
#include "agent/agent_loop_internal.h"

#include "agent/dynamic_skill_registry.h"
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
  // PLUGIN_RECORD_TYPE 斜杠语法与 ignorable: true 契约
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
  if (event_type == "environment/change" && !compat::isExactEnvironmentChangeData(data)) {
    return Error::make(ErrorDomain::Format, "INVALID_ENVIRONMENT_CHANGE_DATA",
                       "environment/change data must contain only a non-empty string id");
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
  const std::string src_kind =
      msg.source.is_object() ? msg.source.value("kind", std::string{}) : std::string{};
  // 原地续跑语义：source.kind == "retry" 且无文本/附件时保持 content 为空数组 []
  const bool empty_retry_marker = (src_kind == "retry" && text.empty() && extra_blocks.empty());
  if (!empty_retry_marker && (!text.empty() || extra_blocks.empty())) {
    msg.content.push_back({llm::ContentBlock::Type::Text, std::move(text)});
  }
  for (auto& blk : extra_blocks) msg.content.push_back(std::move(blk));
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
  // 入队已写入持久日志，通知所有等待新输入的观察者（wait_agent 等）
  nudgeInboxSignals();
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

Result<bool> AgentLoop::steerQueuedMessage(std::string_view message_id) {
  std::vector<compat::SessionEvent> splices;
  {
    std::scoped_lock lk(mu_);
    splices = inbox_.steerById(message_id, nowMs());
  }
  if (splices.empty()) return false;
  {
    std::scoped_lock clk(cancel_mu_);
    step_steer_src_.request_stop();
  }
  auto r = appendEventBatch(std::move(splices));
  if (!r) return r.error();
  // 排队消息被转成下一步插话也是一次新的 next-step 输入
  nudgeInboxSignals();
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
  if (next == AgentStatus::Idle) overflow_recoveries_.store(0, std::memory_order_release);
  if (status_.exchange(next, std::memory_order_seq_cst) != next) {
    StreamUpdate u;
    u.kind = StreamUpdate::Kind::StatusChanged;
    u.status = next;
    emit(std::move(u));
  }
}

Result<std::vector<compat::SessionSeq>> AgentLoop::appendEventBatch(std::vector<compat::SessionEvent> batch) {
  return appendEventBatchIf(std::move(batch), nullptr);
}

Result<std::vector<compat::SessionSeq>> AgentLoop::appendEventBatchIf(
    std::vector<compat::SessionEvent> batch,
    const std::function<Result<void>(const std::vector<compat::SessionEvent>&)>& precondition) {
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
    if (precondition) {
      std::shared_lock<std::shared_mutex> check_lk(events_mu_);
      if (auto pr = precondition(events_); !pr) return pr.error();
    }
    compat::SessionSeq seq = write_handle_.nextSeq();
    uint64_t generation_bumps = 0;
    std::optional<compat::SessionSeq> batch_header_seq;
    // 记录同批 compaction/start 与 compaction/summary 分配前的占位序号与分配后的真实序号，精确回填检查点引用
    std::optional<std::pair<compat::SessionSeq, compat::SessionSeq>> batch_compaction_start_remap;
    std::optional<std::pair<compat::SessionSeq, compat::SessionSeq>> batch_compaction_summary_remap;
    bool has_replace = false;
    for (auto& ev : batch) {
      if (ev.type == "environment/change" &&
          (ev.ignorable || !compat::isExactEnvironmentChangeData(ev.data))) {
        return Error::make(ErrorDomain::Format, "INVALID_ENVIRONMENT_CHANGE_DATA",
                           "environment/change must be non-ignorable and contain only a non-empty string id");
      }
      const compat::SessionSeq placeholder_seq = ev.seq;
      ev.seq = seq++;
      if (ev.type == "request/header") {
        batch_header_seq = ev.seq;
      } else if (ev.type == "developer/message" && batch_header_seq.has_value() &&
                 ev.data.is_object() && ev.data.contains("headerSeq")) {
        // 原子绑定同批次 request/header 的真实落盘 seq，消除并发追加导致的 headerSeq 竞态漂移
        ev.data["headerSeq"] = *batch_header_seq;
      } else if (ev.type == "compaction/start") {
        batch_compaction_start_remap = std::make_pair(placeholder_seq, ev.seq);
      } else if (ev.type == "compaction/summary") {
        batch_compaction_summary_remap = std::make_pair(placeholder_seq, ev.seq);
      } else if (ev.type == "user/message" &&
                 std::holds_alternative<compat::SurfaceReplace>(ev.surface_op) &&
                 ev.data.is_object() && ev.data.contains("source") && ev.data["source"].is_object() &&
                 ev.data["source"].value("kind", std::string{}) == "compact-checkpoint" &&
                 !ev.source_event_seqs.empty()) {
        // 仅当检查点槽位精确匹配哨兵 0 或同批前序事件占位序号时回填，绝不盲改真实历史 shadowed_seqs
        auto matchesSlot = [](compat::SessionSeq val, compat::SessionSeq placeholder) noexcept {
          return val == 0 || val == placeholder;
        };
        if (batch_compaction_start_remap.has_value()) {
          if (matchesSlot(ev.source_event_seqs[0], batch_compaction_start_remap->first)) {
            ev.source_event_seqs[0] = batch_compaction_start_remap->second;
          }
          if (batch_compaction_summary_remap.has_value() && ev.source_event_seqs.size() >= 2 &&
              matchesSlot(ev.source_event_seqs[1], batch_compaction_summary_remap->first)) {
            ev.source_event_seqs[1] = batch_compaction_summary_remap->second;
          }
        } else if (batch_compaction_summary_remap.has_value()) {
          if (ev.source_event_seqs.size() >= 2 &&
              matchesSlot(ev.source_event_seqs[1], batch_compaction_summary_remap->first) &&
              !matchesSlot(ev.source_event_seqs[0], batch_compaction_summary_remap->first)) {
            ev.source_event_seqs[1] = batch_compaction_summary_remap->second;
          } else if (matchesSlot(ev.source_event_seqs[0], batch_compaction_summary_remap->first)) {
            ev.source_event_seqs[0] = batch_compaction_summary_remap->second;
          }
        }
      }
      if (!compat::isUpstreamKnownSessionEventType(ev.type)) {
        ev.ignorable = true;
      }
      if (std::holds_alternative<compat::SurfaceReplace>(ev.surface_op)) {
        has_replace = true;
        ++generation_bumps;
      } else if (ev.type == "image/offload" && ev.data.is_object() && ev.data.contains("targets") &&
                 ev.data["targets"].is_array() && !ev.data["targets"].empty()) {
        // image/offload 属于投影型内容变更：推进内容代次，使下一请求头开启新 series
        ++generation_bumps;
      }
      assigned.push_back(ev.seq);
    }
    // 先将完整未裁剪事件持久化落盘，再向内存 events_ 写入精简副本，保证磁盘原始记录 100% 无损
    auto res = write_handle_.appendEvents(batch);
    if (!res) return res.error();
    if (generation_bumps > 0) {
      surface_content_generation_.fetch_add(generation_bumps, std::memory_order_acq_rel);
    }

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

Result<void> AgentLoop::returnPendingInboxClaims() {
  std::vector<compat::SessionEvent> splices;
  AgentInbox backup;
  {
    std::scoped_lock lk(mu_);
    backup = inbox_;
    splices = inbox_.returnPendingClaims(nowMs());
  }
  if (splices.empty()) return Result<void>::success();
  auto r = appendEventBatch(std::move(splices));
  if (!r) {
    // 落盘失败：回滚内存认领状态，保持内存与日志一致
    std::scoped_lock lk(mu_);
    inbox_ = std::move(backup);
    return r.error();
  }
  return Result<void>::success();
}

Result<void> AgentLoop::restoreInterruptedInboxClaims() {
  std::vector<compat::SessionEvent> splices;
  AgentInbox backup;
  {
    std::scoped_lock lk(mu_);
    backup = inbox_;
    splices = inbox_.restoreInterruptedClaims(nowMs());
  }
  if (splices.empty()) return Result<void>::success();
  auto r = appendEventBatch(std::move(splices));
  if (!r) {
    std::scoped_lock lk(mu_);
    inbox_ = std::move(backup);
    return r.error();
  }
  return Result<void>::success();
}

Result<void> AgentLoop::recoverOrphanedTurnIfNeeded() {
  auto closers = withEventsRead([](const std::vector<compat::SessionEvent>& evs) {
    return computeInterruptedTurnClosers(evs, 0, nowMs());
  });
  bool closes_turn = false;
  for (const auto& ev : closers) {
    if (ev.type == "turn/end") closes_turn = true;
  }
  if (!closers.empty()) {
    DSH_LOG_WARN("agent", "Recovering interrupted V4 turn in session=" + sessionId());
    auto r = appendEventBatch(std::move(closers));
    if (!r) return r.error();
    if (closes_turn) {
      // 未打开 step 的认领随 interrupted turn/end 转为待恢复 claim，随后立即归还 next-turn 队首
      std::scoped_lock lk(mu_);
      inbox_.markTurnEnded("interrupted");
    }
  }
  return restoreInterruptedInboxClaims();
}

Result<bool> AgentLoop::mutateGoalEvent(
    const std::function<std::optional<std::pair<int64_t, nlohmann::json>>(
        const std::optional<GoalRecord>& cur)>& builder) {
  return mutateGoalEventBatch([&](const std::optional<GoalRecord>& cur) -> std::vector<compat::SessionEvent> {
    auto built = builder(cur);
    if (!built.has_value()) return {};
    return {{"goal/change", 0, built->first, std::move(built->second)}};
  });
}

Result<bool> AgentLoop::mutateGoalEventBatch(
    const std::function<std::vector<compat::SessionEvent>(const std::optional<GoalRecord>& cur)>& builder) {
  std::scoped_lock glk(goal_mu_);
  const auto cur = withEventsRead([](const std::vector<compat::SessionEvent>& evs) {
    return reconstructActiveGoal(evs);
  });
  auto batch = builder(cur);
  if (batch.empty()) return false;
  // appendEventBatch 内部会在写入 goal/change(active) 时同步置位 goal_armed_
  auto wr = appendEventBatch(std::move(batch));
  if (!wr) return wr.error();
  return true;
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
  auto buildItem = [](const llm::Message& msg, bool steering) {
    PendingInboxItem item;
    item.id = msg.id;
    item.steering = steering;
    for (const auto& blk : msg.content) {
      if (blk.type == llm::ContentBlock::Type::Text) {
        if (!blk.text.empty()) {
          if (!item.text.empty()) item.text.push_back('\n');
          item.text.append(blk.text);
        }
      } else {
        item.has_non_text = true;
        if (blk.type == llm::ContentBlock::Type::Image || blk.type == llm::ContentBlock::Type::File) {
          PendingInboxAttachment att;
          att.is_image = (blk.type == llm::ContentBlock::Type::Image);
          att.attachment_id = blk.image_hash;
          att.name = blk.file_name;
          att.bytes = blk.file_bytes;
          att.width = blk.image_width;
          att.height = blk.image_height;
          item.attachments.push_back(std::move(att));
        }
      }
    }
    return item;
  };
  std::scoped_lock lk(mu_);
  for (const auto& msg : inbox_.nextStepQueue()) {
    const std::string kind = msg.source.is_object() ? msg.source.value("kind", std::string{}) : std::string{};
    if (kind != "steering") continue;
    out.push_back(buildItem(msg, true));
  }
  for (const auto& msg : inbox_.nextTurnQueue()) {
    const std::string kind = msg.source.is_object() ? msg.source.value("kind", std::string{}) : std::string{};
    // 被归还的 next-step 插话以原 source 落回 next-turn 队首，仍属待展示的排队输入
    if (kind != "user" && kind != "steering" && !kind.empty()) continue;
    out.push_back(buildItem(msg, false));
  }
  return out;
}

uint64_t AgentLoop::subscribeInboxSignal(std::function<void()> listener) {
  std::scoped_lock lk(inbox_signal_mu_);
  const uint64_t id = next_inbox_signal_id_++;
  inbox_signal_listeners_.emplace(id, std::move(listener));
  return id;
}

void AgentLoop::unsubscribeInboxSignal(uint64_t id) {
  std::scoped_lock lk(inbox_signal_mu_);
  inbox_signal_listeners_.erase(id);
}

void AgentLoop::nudgeInboxSignals() {
  std::vector<std::function<void()>> listeners;
  {
    std::scoped_lock lk(inbox_signal_mu_);
    listeners.reserve(inbox_signal_listeners_.size());
    for (const auto& [_, fn] : inbox_signal_listeners_) listeners.push_back(fn);
  }
  // 回调在信号锁外执行，避免与等待方持有的互斥量形成锁序反转
  for (auto& fn : listeners) {
    if (fn) fn();
  }
}

std::vector<std::string> AgentLoop::pendingNextStepMessageIds() const {
  std::vector<std::string> out;
  std::scoped_lock lk(mu_);
  for (const auto& msg : inbox_.nextStepQueue()) out.push_back(msg.id);
  return out;
}

}  // namespace dsh::agent
