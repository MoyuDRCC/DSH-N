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
  ContextGovConfig context_gov;
  llm::ModelSelection current_selection;
  std::function<std::vector<compat::SessionEvent>(bool& out_unclosed)> snapshot_events;
  std::function<Result<compat::SessionSeq>(compat::SessionEvent)> append_single;
  std::function<Result<std::vector<compat::SessionSeq>>(
      const CompactionRange&, std::vector<compat::SessionEvent>)> commit_if_span_stable;
  std::function<std::optional<std::vector<compat::SessionEvent>>()> offload_earliest_images;
  std::function<void()> mark_resumed_header_pending;
};

namespace {

int64_t nowMs() { return nowEpochMs(); }

// 校验异步摘要期间选定的压缩区间 [start_seq..end_seq] 在当前 Surface 上仍保持完全一致
bool isSelectedSpanStable(const std::vector<compat::SessionEvent>& events,
                          const CompactionRange& span) {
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
                                             const CompactionRunOptions& run_options,
                                             const llm::ModelSelection& comp_sel,
                                             const std::vector<llm::ToolSchema>& comp_tools,
                                             std::optional<int> open_turn,
                                             int64_t summary_max_tokens,
                                             std::string_view focus_instructions,
                                             const std::optional<std::string>& source_command_id,
                                             std::stop_token stop) {
  bool already_compacting = false;
  auto snap = hooks.snapshot_events(already_compacting);
  if (already_compacting) {
    return Error::make(ErrorDomain::LockContention, "COMPACTION_ALREADY_ACTIVE",
                       "Compaction already in progress: unclosed compaction/start exists in session");
  }
  const bool supports_images = modelSupportsImages(hooks.providers, comp_sel);
  const auto measurement = measureConversationTokens(snap, comp_tools, supports_images);
  auto span = selectCompactionRange(snap, measurement, run_options.retain_tokens, run_options.keep_unread);
  if (!span.has_value()) return false;
  CompactionRunOptions effective = run_options;
  if (run_options.pressure_limit_tokens.has_value()) {
    effective.checkpoint_limit_tokens =
        *run_options.pressure_limit_tokens - (measurement.total_tokens - span->route_tokens);
  }
  // 只保留属于本次已选范围的省略节点，避免陈旧/越界 seq 写入 summary。
  std::erase_if(effective.omitted_seqs, [&](compat::SessionSeq seq) {
    return std::find(span->shadowed_seqs.begin(), span->shadowed_seqs.end(), seq) == span->shadowed_seqs.end();
  });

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
      snap, *span, effective, hooks.providers, comp_sel, comp_tools, hooks.attachments,
      start_ev.seq + 1, 0, open_turn, source_command_id, summary_max_tokens,
      stop, hooks.session_id, cid, /*emit_start_event=*/false,
      focus_instructions, hooks.offload_earliest_images, &hooks.context_gov, &hooks.current_selection);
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
      options().context_gov,
      options().selection,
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
      [this](const CompactionRange& span, std::vector<compat::SessionEvent> batch) {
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
  if (!options().context_gov.compaction_config_valid) {
    return Error::make(ErrorDomain::Format, "COMPACTION_CONFIG_INVALID",
                       "Cannot compact: compaction-basic configuration is invalid; automatic compaction is disabled");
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
  int64_t ctx_win = 0;
  if (auto prov = providers_->find(loop_opts.selection.provider)) ctx_win = prov->info().default_context_window;
  if (auto mdef = providers_->findModelDefinition(loop_opts.selection.provider, loop_opts.selection.model);
      mdef && mdef->context_window > 0) {
    ctx_win = mdef->context_window;
  }
  const auto& manual_policy = resolveCompactionPolicy(loop_opts.context_gov, loop_opts.selection.provider,
                                                      loop_opts.selection.model);
  // 手动 /compact 统一走 selectCompactionRange：retain=0、keepUnread=true，未读工具结果留在检查点后。
  const auto run_options = makeCompactionRunOptions(manual_policy, CompactionTrigger::Manual, ctx_win,
                                                     loop_opts.selection.max_tokens);
  if (!opts.static_summary_override.empty()) {
    bool already_compacting = false;
    auto evs = withEventsRead([&](const auto& snap) {
      already_compacting = hasUnclosedCompactionStart(snap);
      if (already_compacting) return std::vector<compat::SessionEvent>{};
      return buildCompactionEvents(
          snap, opts.static_summary_override, 0, nowMs(), run_options, std::nullopt, opts.source_command_id);
    });
    if (already_compacting) {
      return Error::make(ErrorDomain::LockContention, "COMPACTION_ALREADY_ACTIVE",
                         "Compaction already in progress: unclosed compaction/start exists in session");
    }
    if (evs.empty()) return false;
    if (auto r = appendEventBatch(std::move(evs)); !r) return r.error();
    std::scoped_lock lk(mu_);
    resumed_header_pending_ = true;
    pressure_failure_target_.clear();
    pressure_failure_count_ = 0;
    return true;
  }

  const auto prev_tools = withEventsRead([](const auto& snap) {
    return RequestHeaderTracker(snap).previousHeaderTools();
  });
  const auto hooks = makeCompactionTxHooks();
  auto tx = runLlmCompactionTransactionCore(
      hooks, run_options, loop_opts.selection, prev_tools, std::nullopt, loop_opts.context_gov.summary_max_tokens,
      opts.focus_instructions, opts.source_command_id, turn_stop_src_.get_token());
  if (!tx) {
    if (turn_stop_src_.stop_requested() || external_stop.stop_requested() ||
        tx.error().domain == ErrorDomain::Cancelled) {
      last_turn_cancelled_.store(true, std::memory_order_release);
    }
    return tx.error();
  }
  if (!tx.value()) return false;
  pressure_failure_target_.clear();
  pressure_failure_count_ = 0;
  return true;
}

Result<bool> AgentLoop::executeLlmCompactionTransaction(const CompactionRunOptions& run_options,
                                                        const llm::ModelSelection& comp_sel,
                                                        const std::vector<llm::ToolSchema>& comp_tools,
                                                        std::optional<int> open_turn,
                                                        int64_t summary_max_tokens,
                                                        std::stop_token stop) {
  const auto hooks = makeCompactionTxHooks();
  return runLlmCompactionTransactionCore(
      hooks, run_options, comp_sel, comp_tools, open_turn, summary_max_tokens, {}, std::nullopt, stop);
}

Result<bool> AgentLoop::runCompactionPass(const StepRuntimeBundle& ctx,
                                          const CompactionRunOptions& run_options,
                                          const llm::ModelSelection& comp_sel,
                                          const std::vector<llm::ToolSchema>& comp_tools,
                                          bool reconcile_after,
                                          std::stop_token turn_stop,
                                          CompactionPassReport* report) {
  if (report) *report = {};
  if (!ctx.opts.context_gov.compaction_config_valid) return false;
  auto cancelled = []() {
    return Error::make(ErrorDomain::Cancelled, "CANCELLED", "Compaction cancelled");
  };
  if (turn_stop.stop_requested()) return cancelled();
  if (ctx.preset.id != "minimal") {
    auto prunes = withEventsRead([&](const std::vector<compat::SessionEvent>& evs) {
      return buildToolResultPruneEvents(evs, 0, nowMs(), ctx.opts.context_gov);
    });
    if (!prunes.empty()) {
      if (auto pr = appendEventBatch(std::move(prunes)); !pr) return pr.error();
    }
  }
  if (turn_stop.stop_requested()) return cancelled();
  const bool comp_supports_images = modelSupportsImages(providers_, comp_sel);
  auto measureCurrentTokens = [&]() {
    return withEventsRead([&](const std::vector<compat::SessionEvent>& evs) {
      return measureConversationTokens(evs, comp_tools, comp_supports_images).total_tokens;
    });
  };
  if (run_options.pressure_limit_tokens.has_value()) {
    if (measureCurrentTokens() < *run_options.pressure_limit_tokens) return true;
  } else if (run_options.retain_tokens > 0 && measureCurrentTokens() <= ctx.compact_trigger) {
    return true;
  }
  if (run_options.summary_paused) return true;
  // 单次压力检查最多自动摘要一次（compactionRetries 已退役）。
  auto tx = executeLlmCompactionTransaction(
      run_options, comp_sel, comp_tools, ctx.turn, ctx.opts.context_gov.summary_max_tokens, turn_stop);
  if (!tx) {
    if (tx.error().domain == ErrorDomain::Cancelled || turn_stop.stop_requested()) {
      return tx.error().domain == ErrorDomain::Cancelled ? tx.error() : cancelled();
    }
    if (tx.error().domain == ErrorDomain::Io || tx.error().domain == ErrorDomain::LockContention) {
      return tx.error();
    }
    DSH_LOG_WARN("agent", "Compaction skipped due to summarizer failure: " + tx.error().message);
    if (report) {
      report->failed = true;
      report->error_code = tx.error().code;
      report->error_message = tx.error().message;
    }
    return false;
  }
  if (turn_stop.stop_requested()) return cancelled();
  if (!tx.value()) return false;
  if (report) report->committed = true;
  pressure_failure_target_.clear();
  pressure_failure_count_ = 0;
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
