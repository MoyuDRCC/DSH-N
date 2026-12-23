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

namespace {

// 构造非图片 File 附件块的执行世界只读路径解析回调（LocalWorld 返回本机只读副本路径，SshWorld 返回 nullopt 降级）
llm::FileWorldPathResolver makeFileWorldPathResolver(
    std::shared_ptr<IExecutionWorld> world,
    std::shared_ptr<compat::AttachmentStore> attachments) {
  return [w = std::move(world), att = std::move(attachments)](
             const llm::ContentBlock& b) -> std::optional<std::string> {
    if (b.type != llm::ContentBlock::Type::File || !w || !att || b.image_hash.empty()) {
      return std::nullopt;
    }
    std::error_code ec;
    std::filesystem::path host_path = att->fileHostPath(b.image_hash, b.file_name);
    if (host_path.empty() || !std::filesystem::exists(compat::toNativeLongPath(host_path), ec)) {
      ec.clear();
      const auto obj_path = att->fileObjectPath(b.image_hash);
      if (obj_path.empty() || !std::filesystem::exists(compat::toNativeLongPath(obj_path), ec)) {
        return std::nullopt;
      }
      host_path = obj_path;
    }
    const std::string host_path_utf8 = utf::wideToUtf8(host_path.wstring());
    return w->processPathFromHostPath(host_path_utf8);
  };
}

}  // namespace

Result<void> AgentLoop::reconcileStepRequestHeader(const StepRuntimeBundle& ctx) {
  compat::SessionSeq peek_seq = 0;
  {
    std::scoped_lock lk(write_mu_);
    peek_seq = write_handle_.nextSeq();
  }
  const uint64_t prev_request_generation = request_surface_generation_;
  const bool prev_header_logged = request_header_logged_;
  const bool prev_resumed_pending = resumed_header_pending_;
  auto hdr_evs = ctx.header_tracker.reconcile(
      ctx.step_ctx.selection, ctx.step_ctx.tool_schemas, ctx.ctx_win,
      resumed_header_pending_, request_header_logged_, request_surface_generation_,
      surface_content_generation_.load(std::memory_order_acquire), peek_seq, ctx.turn, ctx.step, nowMs());
  if (!hdr_evs.empty()) {
    if (auto r = appendEventBatch(std::move(hdr_evs)); !r) {
      // 落盘失败回滚 series 归属状态，避免下次请求误判代次已对齐
      request_surface_generation_ = prev_request_generation;
      request_header_logged_ = prev_header_logged;
      resumed_header_pending_ = prev_resumed_pending;
      return r.error();
    }
  }
  return Result<void>::success();
}

Result<AgentLoop::StepLlmOutcome> AgentLoop::executeStepLlmWithRetry(
    const StepRuntimeBundle& ctx,
    const std::shared_ptr<llm::ILlmProvider>& provider,
    std::stop_token turn_stop) {
  StepLlmOutcome out;
  int retry_attempt = 0;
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
    auto cur_world = ctx.opts.world_resolver
                         ? ctx.opts.world_resolver(sessionId(), ctx.opts.workspace_root)
                         : ctx.opts.world;
    req.resolve_file_world_path = makeFileWorldPathResolver(cur_world, attachments_);
    std::optional<compat::DeepSeekSessionLogSlice> log_slice;
    std::optional<int64_t> disk_after;
    // session-log-deepseek 域名门控：仅向官方 DeepSeek 推理端点按需上传会话日志切片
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
    if (llm_res) {
      overflow_recoveries_.store(0, std::memory_order_release);
      return out;
    }

    const Error err = llm_res.error();
    if (auto ar = appendEvent({"assistant/attempt", 0, nowMs(),
                               {{"turn", ctx.turn}, {"step", ctx.step}, {"stream", out.acc.compactRecordsJson()}}});
        !ar) {
      return ar.error();
    }

    const auto& overflow_policy = resolveCompactionPolicy(
        ctx.opts.context_gov, ctx.step_ctx.selection.provider, ctx.step_ctx.selection.model);
    if (isContextOverflowError(err) &&
        overflow_recoveries_.load(std::memory_order_acquire) < overflow_policy.max_overflow_retries &&
        ctx.opts.context_gov.compaction_config_valid && ctx.opts.context_gov.compaction_auto) {
      const auto& prev_tools = ctx.header_tracker.previousHeaderTools();
      const auto& comp_tools = prev_tools.empty() ? ctx.step_ctx.tool_schemas : prev_tools;
      auto run_options = makeCompactionRunOptions(
          overflow_policy, CompactionTrigger::ContextOverflow, ctx.ctx_win, ctx.step_ctx.selection.max_tokens);
      CompactionPassReport report;
      auto cr = runCompactionPass(ctx, run_options, ctx.step_ctx.selection, comp_tools, true, turn_stop, &report);
      if (!cr) return cr.error();
      if (turn_stop.stop_requested()) {
        return Error::make(ErrorDomain::Cancelled, "CANCELLED", "Compaction cancelled");
      }
      // 只有确实落盘了 replacement 且继续重试时才消耗一次溢出恢复预算。
      if (cr.value() && report.committed) {
        overflow_recoveries_.fetch_add(1, std::memory_order_acq_rel);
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
    if (!retry_after_too_long && retry_policy.shouldRetry(err) &&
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

}  // namespace dsh::agent
