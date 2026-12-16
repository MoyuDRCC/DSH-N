#include "agent/agent_loop.h"

#include "agent/preset_registry.h"
#include "agent/surface.h"
#include "agent/system_prompt.h"
#include "agent/token_meter.h"
#include "agent/turn_maintenance.h"
#include "base/crypto.h"
#include "base/log.h"
#include "base/time_utils.h"

#include <algorithm>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace dsh::agent {

// 流式 LLM 压缩事务核心编排钩子（供自动压力压缩与手动 /compact 复用，保持严格锁序）
struct AgentLoop::CompactionTxHooks {
  std::string session_id;
  std::shared_ptr<llm::ProviderRegistry> providers;
  const compat::AttachmentStore* attachments = nullptr;
  std::function<std::vector<compat::SessionEvent>(bool& out_unclosed)> snapshot_events;
  std::function<Result<compat::SessionSeq>(compat::SessionEvent)> append_single;
  std::function<Result<std::vector<compat::SessionSeq>>(
      const BalancedCompactionSpan&, std::vector<compat::SessionEvent>)> commit_if_span_stable;
  std::function<std::optional<std::vector<compat::SessionEvent>>()> offload_earliest_images;
  std::function<void()> mark_resumed_header_pending;
};

namespace {

int64_t nowMs() { return nowEpochMs(); }

// 校验异步摘要期间选定的压缩区间 [start_seq..end_seq] 在当前 Surface 上仍保持完全一致
bool isSelectedSpanStable(const std::vector<compat::SessionEvent>& events,
                          const BalancedCompactionSpan& span) {
  const auto nodes = buildSurfaceNodes(events);
  size_t start_idx = nodes.size();
  size_t end_idx = nodes.size();
  for (size_t i = 0; i < nodes.size(); ++i) {
    if (nodes[i].seq == span.start_seq) start_idx = i;
    if (nodes[i].seq == span.end_seq) end_idx = i;
  }
  if (start_idx >= nodes.size() || end_idx >= nodes.size() || start_idx > end_idx) {
    return false;
  }
  if (end_idx - start_idx + 1 != span.shadowed_seqs.size()) {
    return false;
  }
  for (size_t k = 0; k < span.shadowed_seqs.size(); ++k) {
    if (nodes[start_idx + k].seq != span.shadowed_seqs[k]) {
      return false;
    }
  }
  return true;
}

// 执行一次完整的流式 LLM 压缩事务：持久化 compaction/start -> 流式生成检查点 -> 稳态校验并原子落盘（失败必闭合 end）
Result<bool> runLlmCompactionTransactionCore(const AgentLoop::CompactionTxHooks& hooks,
                                             int64_t retain_tok,
                                             const llm::ModelSelection& comp_sel,
                                             const std::vector<llm::ToolSchema>& comp_tools,
                                             std::optional<int> open_turn,
                                             int summary_max_tokens,
                                             std::string_view focus_instructions,
                                             const std::optional<std::string>& source_command_id,
                                             std::stop_token stop) {
  bool already_compacting = false;
  auto snap = hooks.snapshot_events(already_compacting);
  if (already_compacting) {
    return Error::make(ErrorDomain::LockContention, "COMPACTION_ALREADY_ACTIVE",
                       "Compaction already in progress: unclosed compaction/start exists in session");
  }
  auto span = findBalancedCompactionSpan(snap, retain_tok);
  if (!span.has_value()) return false;

  const std::string cid = "cmp-" + crypto::randomUuidV4();
  const nlohmann::json turn_val = open_turn.has_value() ? nlohmann::json(*open_turn) : nlohmann::json(nullptr);
  nlohmann::json start_data = {{"compactionId", cid}, {"turn", turn_val}};
  if (source_command_id.has_value()) start_data["sourceCommandId"] = *source_command_id;

  compat::SessionEvent start_ev{"compaction/start", 0, nowMs(), std::move(start_data)};
  auto sr = hooks.append_single(start_ev);
  if (!sr) return sr.error();
  start_ev.seq = sr.value();
  // 将已落盘的 compaction/start 附加到只读快照尾部，使 sourceEventSeqs 精确记录真实 start_seq
  snap.push_back(start_ev);

  auto emitFailureEnd = [&](const std::string& err_msg) {
    nlohmann::json end_data = {{"compactionId", cid}, {"turn", turn_val}, {"error", err_msg}};
    if (source_command_id.has_value()) end_data["sourceCommandId"] = *source_command_id;
    (void)hooks.append_single({"compaction/end", 0, nowMs(), std::move(end_data)});
  };

  // now_ms=0 令 runStreamingLlmCompaction 在流式摘要完成后实时打时间戳，准确记录压缩耗时
  auto comp_res = runStreamingLlmCompaction(
      snap, *span, hooks.providers, comp_sel, comp_tools, hooks.attachments,
      start_ev.seq + 1, 0, open_turn, source_command_id, summary_max_tokens,
      stop, hooks.session_id, cid, /*emit_start_event=*/false,
      focus_instructions, hooks.offload_earliest_images);
  snap.clear();
  snap.shrink_to_fit();
  if (!comp_res) {
    emitFailureEnd(comp_res.error().message);
    return comp_res.error();
  }

  // 在同一 write_mu_ 临界区内原子完成稳态校验与批量落盘，消除 TOCTOU；任一失败均闭合 compaction/start
  auto cr = hooks.commit_if_span_stable(*span, std::move(comp_res.value()));
  if (!cr) {
    emitFailureEnd(cr.error().message);
    return cr.error();
  }
  hooks.mark_resumed_header_pending();
  return true;
}

}  // namespace

AgentLoop::CompactionTxHooks AgentLoop::makeCompactionTxHooks() {
  return CompactionTxHooks{
      sessionId(),
      providers_,
      attachments_.get(),
      [this](bool& out_unclosed) {
        return withEventsRead([&](const auto& evs) {
          out_unclosed = hasUnclosedCompactionStart(evs);
          return out_unclosed ? std::vector<compat::SessionEvent>{} : evs;
        });
      },
      [this](compat::SessionEvent ev) -> Result<compat::SessionSeq> {
        auto r = appendEventBatch({std::move(ev)});
        if (!r) return r.error();
        return r.value().empty() ? compat::SessionSeq{0} : r.value().front();
      },
      [this](const BalancedCompactionSpan& span, std::vector<compat::SessionEvent> batch) {
        return appendEventBatchIf(
            std::move(batch),
            [&span](const std::vector<compat::SessionEvent>& evs) -> Result<void> {
              if (!isSelectedSpanStable(evs, span)) {
                return Error::make(ErrorDomain::Internal, "COMPACTION_SURFACE_CHANGED",
                                   "Selected compaction span changed concurrently during summarization");
              }
              return Result<void>::success();
            });
      },
      [this]() -> std::optional<std::vector<compat::SessionEvent>> {
        // 渐进卸载最早 4 张未卸载图片并返回刷新后的事件快照，供流式摘要在最新 Surface 上重试
        auto off_ev = withEventsRead([](const std::vector<compat::SessionEvent>& evs) {
          const auto victims = findOffloadableImages(evs, 4);
          if (victims.empty()) return std::optional<compat::SessionEvent>{};
          std::map<compat::SessionSeq, std::vector<size_t>> by_seq;
          for (const auto& [vseq, vidx] : victims) by_seq[vseq].push_back(vidx);
          nlohmann::json targets = nlohmann::json::array();
          for (const auto& [vseq, idxs] : by_seq) {
            targets.push_back({{"seq", vseq}, {"imageIndexes", idxs}});
          }
          return std::optional<compat::SessionEvent>(
              compat::SessionEvent{"image/offload", 0, nowMs(), {{"targets", std::move(targets)}}});
        });
        if (!off_ev.has_value()) return std::nullopt;
        if (!appendEvent(std::move(*off_ev))) return std::nullopt;
        return withEventsRead([](const std::vector<compat::SessionEvent>& evs) { return evs; });
      },
      [this]() {
        std::scoped_lock lk(mu_);
        resumed_header_pending_ = true;
      },
  };
}

Result<void> AgentLoop::compactHistory(std::string_view summary_markdown, std::stop_token external_stop) {
  CompactOptions opts;
  opts.static_summary_override.assign(summary_markdown);
  auto r = compactHistoryWithOptions(opts, external_stop);
  if (!r) return r.error();
  return Result<void>::success();
}

Result<bool> AgentLoop::compactHistoryWithOptions(const CompactOptions& opts, std::stop_token external_stop) {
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
    ~StatusReset() {
      self->flushPendingPlanIntentIfSafe();
      self->setStatus(AgentStatus::Idle);
    }
  } reset{this};

  const AgentOptions loop_opts = options();
  if (!opts.static_summary_override.empty()) {
    bool already_compacting = false;
    auto evs = withEventsRead([&](const auto& snap) {
      already_compacting = hasUnclosedCompactionStart(snap);
      if (already_compacting) return std::vector<compat::SessionEvent>{};
      return buildCompactionEvents(
          snap, opts.static_summary_override, 0, nowMs(), 4, std::nullopt, opts.source_command_id);
    });
    if (already_compacting) {
      return Error::make(ErrorDomain::LockContention, "COMPACTION_ALREADY_ACTIVE",
                         "Compaction already in progress: unclosed compaction/start exists in session");
    }
    if (evs.empty()) return false;
    if (auto r = appendEventBatch(std::move(evs)); !r) return r.error();
    std::scoped_lock lk(mu_);
    resumed_header_pending_ = true;
    return true;
  }

  const auto prev_tools = withEventsRead([](const auto& snap) {
    return RequestHeaderTracker(snap).previousHeaderTools();
  });
  const auto hooks = makeCompactionTxHooks();
  // 对齐原版 compactNow：手动 /compact 使用 retain=0 强制执行一次有效压缩
  auto tx = runLlmCompactionTransactionCore(
      hooks, 0, loop_opts.selection, prev_tools, std::nullopt, loop_opts.context_gov.summary_max_tokens,
      opts.focus_instructions, opts.source_command_id, turn_stop_src_.get_token());
  if (!tx) {
    if (turn_stop_src_.stop_requested() || external_stop.stop_requested() ||
        tx.error().domain == ErrorDomain::Cancelled) {
      last_turn_cancelled_.store(true, std::memory_order_release);
    }
    return tx.error();
  }
  return tx.value();
}

Result<bool> AgentLoop::executeLlmCompactionTransaction(int64_t retain_tok,
                                                        const llm::ModelSelection& comp_sel,
                                                        const std::vector<llm::ToolSchema>& comp_tools,
                                                        std::optional<int> open_turn,
                                                        int summary_max_tokens,
                                                        std::stop_token stop) {
  const auto hooks = makeCompactionTxHooks();
  return runLlmCompactionTransactionCore(
      hooks, retain_tok, comp_sel, comp_tools, open_turn, summary_max_tokens, {}, std::nullopt, stop);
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
  // 常规压力压缩按 compaction_retries 最多尝试 1 + retries 次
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

}  // namespace dsh::agent
