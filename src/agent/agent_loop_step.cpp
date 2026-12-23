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
#include <exception>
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

  auto cancelled_error = []() {
    return Error::make(ErrorDomain::Cancelled, "CANCELLED", "Compaction cancelled");
  };
  auto surfaceReplaceGeneration = [&]() -> uint64_t {
    uint64_t generation = 0;
    withEventsRead([&](const std::vector<compat::SessionEvent>& evs) {
      SurfaceAccumulator acc;
      for (const auto& ev : evs) acc.feed(ev);
      generation = acc.replaceGeneration();
    });
    return generation;
  };

  while (true) {
    out.acc = llm::AssistantStreamAccumulator{};
    out.recorded_prefix_digest.clear();
    out.attempt_already_appended = false;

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
            // 若尾段遥测事件在关闭上传期间被跳过，开启上传后需由 nextSeq 校验触发磁盘补扫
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

    bool attempt_started = false;
    req.on_attempt_started = [&attempt_started]() { attempt_started = true; };
    const int64_t attempt_start_ms = nowEpochMs();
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
    const int64_t attempt_end_ms = std::max(attempt_start_ms, nowEpochMs());

    // 用户取消：不派发 request-finish；保留现有 interrupted assistant/message 语义。
    if (turn_stop.stop_requested()) {
      out.aborted = true;
      return out;
    }

    std::optional<Error> failure;
    std::string finish_reason;
    if (!llm_res) {
      // provider 尚未真正开始推理传输（协议/鉴权/参数/附件/图片归一化等预检失败）：
      // 直接返回错误，不落 assistant/attempt、不派发 request-finish、不进 llm-retry。
      if (!attempt_started) return llm_res.error();
      failure = llm_res.error();
      finish_reason = failure->domain == ErrorDomain::Cancelled ? "aborted" : "error";
      // 失败 attempt 必须在派发 request-finish 前落盘；后续重试/取消不重复写。
      if (auto ar = appendEvent({"assistant/attempt", 0, nowMs(),
                                 {{"turn", ctx.turn}, {"step", ctx.step}, {"stream", out.acc.compactRecordsJson()}}});
          !ar) {
        return ar.error();
      }
      out.attempt_already_appended = true;
    } else {
      const auto& raw_reason = out.acc.finishReason();
      if (raw_reason == "tool_calls" || raw_reason == "tool-calls" || raw_reason == "tool_use") {
        finish_reason = "tool-calls";
      } else if (raw_reason == "length" || raw_reason == "max_tokens" || raw_reason == "max-tokens") {
        finish_reason = "max-tokens";
      } else {
        finish_reason = "stop";
      }
    }

    RequestFinishContext finish_ctx;
    finish_ctx.session = makeSessionRef();
    finish_ctx.turn = ctx.turn;
    finish_ctx.step = ctx.step;
    finish_ctx.attempt_id = "att-" + crypto::randomUuidV4();
    finish_ctx.config = ctx.step_ctx.selection;
    finish_ctx.reason = finish_reason;
    finish_ctx.failure = failure;
    finish_ctx.usage = out.acc.usage();
    // 成功 finish 携带 provider 本次调低的 cap；失败 attempt 不带（reason 也不是 max-tokens）。
    finish_ctx.code_max_tokens = failure.has_value() ? std::nullopt : out.acc.finishMaxTokens();
    finish_ctx.start_time_ms = attempt_start_ms;
    finish_ctx.end_time_ms = attempt_end_ms;
    finish_ctx.retry_policy = &retry_policy;
    finish_ctx.signal = turn_stop;

    // 内置 terminal：先 compaction 恢复（overflow / lowered-cap cut），再 image offload 与 llm-retry。
    auto terminal = [&](RequestFinishContext& rc) {
      if (rc.retry) return;
      const auto& overflow_policy = resolveCompactionPolicy(
          ctx.opts.context_gov, ctx.step_ctx.selection.provider, ctx.step_ctx.selection.model);
      auto comp_tool_ref = [&]() -> const std::vector<llm::ToolSchema>& {
        const auto& prev_tools = ctx.header_tracker.previousHeaderTools();
        return prev_tools.empty() ? ctx.step_ctx.tool_schemas : prev_tools;
      };

      if (rc.failure.has_value() && isContextOverflowError(*rc.failure) &&
          ctx.opts.context_gov.compaction_config_valid && ctx.opts.context_gov.compaction_auto &&
          overflow_recoveries_.load(std::memory_order_acquire) < overflow_policy.max_overflow_retries) {
        const uint64_t before_generation = surfaceReplaceGeneration();
        auto run_options = makeCompactionRunOptions(
            overflow_policy, CompactionTrigger::ContextOverflow, ctx.ctx_win,
            ctx.step_ctx.selection.max_tokens);
        CompactionPassReport report;
        auto cr = runCompactionPass(ctx, run_options, ctx.step_ctx.selection, comp_tool_ref(), true, turn_stop, &report);
        if (turn_stop.stop_requested()) {
          if (!cr) rc.listener_error = cr.error();
          return;
        }
        const uint64_t after_generation = surfaceReplaceGeneration();
        const bool durable_progress = after_generation > before_generation || report.committed;
        if (!cr) {
          if (cr.error().domain == ErrorDomain::Cancelled) {
            rc.listener_error = cr.error();
            return;
          }
          if (durable_progress) {
            DSH_LOG_WARN("agent", "context-overflow compaction failed after durable surface progress: " +
                                       cr.error().message + "; retrying from the replacement surface");
            overflow_recoveries_.fetch_add(1, std::memory_order_acq_rel);
            rc.retry = true;
            return;
          }
          DSH_LOG_WARN("agent", "context-overflow compaction failed: " + cr.error().message +
                                   "; preserving original request error");
        } else if (durable_progress) {
          overflow_recoveries_.fetch_add(1, std::memory_order_acq_rel);
          rc.retry = true;
          return;
        } else if (report.failed) {
          DSH_LOG_WARN("agent", "context-overflow compaction failed: " + report.error_message +
                                   "; preserving original request error");
        }
      }

      // 既有图片卸载恢复保留在 compaction 之后、llm-retry 之前。
      if (rc.failure.has_value() && isImageOffloadError(*rc.failure) && !turn_stop.stop_requested()) {
        auto off_ev = withEventsRead([&](const std::vector<compat::SessionEvent>& evs) {
          return buildBatchImageOffloadEvent(evs, *rc.failure, nowMs());
        });
        if (off_ev) {
          if (auto or_res = appendEvent(std::move(*off_ev)); !or_res) {
            rc.listener_error = or_res.error();
            return;
          }
          rc.retry = true;
          return;
        }
      }

      // 调低上限后 max-tokens 截断：有可压范围才重试并在 before_resend 中尝试压缩；
      // 无论压缩成功与否都保留这次重试（cancellation 仍优先）。
      if (rc.reason == "max-tokens" && rc.code_max_tokens.has_value() && !turn_stop.stop_requested() &&
          ctx.opts.context_gov.compaction_config_valid && ctx.opts.context_gov.compaction_auto &&
          overflow_recoveries_.load(std::memory_order_acquire) < overflow_policy.max_overflow_retries) {
        bool has_range = false;
        withEventsRead([&](const std::vector<compat::SessionEvent>& evs) {
          const auto measurement = measureConversationTokens(
              evs, comp_tool_ref(), modelSupportsImages(providers_, ctx.step_ctx.selection));
          has_range = selectCompactionRange(evs, measurement, 0, false).has_value();
        });
        if (turn_stop.stop_requested()) return;
        if (has_range) {
          overflow_recoveries_.fetch_add(1, std::memory_order_acq_rel);
          rc.retry = true;
          rc.before_resend.push_back([this, &ctx, turn_stop, cancelled_error]() -> Result<void> {
            if (turn_stop.stop_requested()) return cancelled_error();
            const auto& policy = resolveCompactionPolicy(
                ctx.opts.context_gov, ctx.step_ctx.selection.provider, ctx.step_ctx.selection.model);
            const auto& prev_tools = ctx.header_tracker.previousHeaderTools();
            const auto& comp_tools = prev_tools.empty() ? ctx.step_ctx.tool_schemas : prev_tools;
            auto run_options = makeCompactionRunOptions(
                policy, CompactionTrigger::ContextOverflow, ctx.ctx_win, ctx.step_ctx.selection.max_tokens);
            CompactionPassReport report;
            auto cr = runCompactionPass(ctx, run_options, ctx.step_ctx.selection, comp_tools, true, turn_stop, &report);
            if (turn_stop.stop_requested()) return cancelled_error();
            if (!cr) {
              if (cr.error().domain == ErrorDomain::Cancelled) return cr.error();
              DSH_LOG_WARN("agent", "context-overflow compaction failed after lowered output cap: " +
                                         cr.error().message + "; sending the request again");
              return Result<void>::success();
            }
            if (report.failed) {
              DSH_LOG_WARN("agent", "context-overflow compaction failed after lowered output cap: " +
                                         report.error_message + "; sending the request again");
            }
            return Result<void>::success();
          });
          return;
        }
      }

      // 未 retry 且失败时执行 llm-retry policy（此时 attempt 已落盘）。
      if (!rc.retry && rc.failure.has_value() && !turn_stop.stop_requested()) {
        const Error& err = *rc.failure;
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
            rc.listener_error = r1.error();
            return;
          }
          sleepInterruptibly(delay_ms, turn_stop);
          if (turn_stop.stop_requested()) return;
          if (auto r2 = appendEvent(buildLlmRetryStartedEvent(
                  ctx.turn, ctx.step, step_retry_id, retry_attempt, nowMs()));
              !r2) {
            rc.listener_error = r2.error();
            return;
          }
          rc.retry = true;
        }
      }
    };

    try {
      if (bus_) {
        bus_->runWaterfall(finish_ctx, terminal);
      } else {
        terminal(finish_ctx);
      }
    } catch (const std::exception& e) {
      finish_ctx.listener_error = Error::make(ErrorDomain::Internal, "REQUEST_FINISH_LISTENER_ERROR",
                                              std::string("request-finish listener failed: ") + e.what());
    } catch (...) {
      finish_ctx.listener_error = Error::make(ErrorDomain::Internal, "REQUEST_FINISH_LISTENER_ERROR",
                                              "request-finish listener failed with an unknown exception");
    }

    if (turn_stop.stop_requested()) {
      out.aborted = true;
      return out;
    }
    if (finish_ctx.listener_error.has_value()) {
      if (!out.attempt_already_appended) {
        if (auto ar = appendEvent({"assistant/attempt", 0, nowMs(),
                                   {{"turn", ctx.turn}, {"step", ctx.step}, {"stream", out.acc.compactRecordsJson()}}});
            !ar) {
          return ar.error();
        }
        out.attempt_already_appended = true;
      }
      out.error = *finish_ctx.listener_error;
      return out;
    }
    if (finish_ctx.retry) {
      if (!out.attempt_already_appended) {
        if (auto ar = appendEvent({"assistant/attempt", 0, nowMs(),
                                   {{"turn", ctx.turn}, {"step", ctx.step}, {"stream", out.acc.compactRecordsJson()}}});
            !ar) {
          return ar.error();
        }
        out.attempt_already_appended = true;
      }
      if (turn_stop.stop_requested()) {
        out.aborted = true;
        return out;
      }
      for (auto& before : finish_ctx.before_resend) {
        if (turn_stop.stop_requested()) {
          out.aborted = true;
          return out;
        }
        Result<void> br = Error::make(ErrorDomain::Internal, "BEFORE_RESEND_FAILED", "unknown");
        try {
          br = before();
        } catch (const std::exception& e) {
          if (turn_stop.stop_requested()) {
            out.aborted = true;
            return out;
          }
          out.error = Error::make(ErrorDomain::Internal, "BEFORE_RESEND_FAILED",
                                  std::string("beforeResend callback failed: ") + e.what());
          return out;
        } catch (...) {
          if (turn_stop.stop_requested()) {
            out.aborted = true;
            return out;
          }
          out.error = Error::make(ErrorDomain::Internal, "BEFORE_RESEND_FAILED",
                                  "beforeResend callback failed with an unknown exception");
          return out;
        }
        if (!br) {
          if (turn_stop.stop_requested()) {
            out.aborted = true;
            return out;
          }
          out.error = br.error();
          return out;
        }
        if (turn_stop.stop_requested()) {
          out.aborted = true;
          return out;
        }
      }
      if (turn_stop.stop_requested()) {
        out.aborted = true;
        return out;
      }
      continue;
    }
    if (finish_ctx.failure.has_value()) {
      out.error = *finish_ctx.failure;
      return out;
    }
    return out;
  }
}

}  // namespace dsh::agent
