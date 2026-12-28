#include "agent/context_gov.h"

#include "agent/surface.h"
#include "agent/token_meter.h"
#include "agent/turn_maintenance.h"
#include "base/crypto.h"
#include "base/log.h"
#include "base/time_utils.h"
#include "base/utf.h"
#include "compat/ds_session_log_slice.h"
#include "compat/paths.h"
#include "llm/output_cap.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <unordered_map>
#include <unordered_set>

namespace dsh::agent {

void applyCompactionBasicConfig(ContextGovConfig& cfg, const compat::CompactionBasicConfig& raw,
                                bool valid, std::string_view error) {
  auto fail = [&](std::string message) {
    cfg.compaction = compat::ResolvedCompactionPolicy{};
    cfg.compaction_model_policies.clear();
    cfg.headroom_tokens = cfg.compaction.headroom_tokens;
    cfg.summary_max_tokens = cfg.compaction.max_tokens;
    cfg.compaction_auto = false;
    cfg.compaction_config_valid = false;
    cfg.compaction_config_error = std::move(message);
  };
  if (!valid) {
    fail(error.empty() ? std::string("compaction-basic configuration is invalid") : std::string(error));
    return;
  }
  auto resolved = compat::resolveCompactionBasicConfig(raw);
  if (!resolved) {
    fail(resolved.error().message);
    return;
  }
  cfg.compaction = resolved.value().defaults;
  cfg.compaction_model_policies = std::move(resolved.value().model_policies);
  cfg.compaction_auto = resolved.value().auto_enabled;
  cfg.compaction_config_valid = true;
  cfg.compaction_config_error.clear();
  cfg.headroom_tokens = cfg.compaction.headroom_tokens;
  cfg.summary_max_tokens = cfg.compaction.max_tokens;
}

const compat::ResolvedCompactionPolicy& resolveCompactionPolicy(const ContextGovConfig& cfg,
                                                                std::string_view provider,
                                                                std::string_view model) {
  for (const auto& p : cfg.compaction_model_policies) {
    if (p.provider == provider && p.model == model) return p.policy;
  }
  return cfg.compaction;
}

CompactionRunOptions makeCompactionRunOptions(const compat::ResolvedCompactionPolicy& policy,
                                               CompactionTrigger trigger,
                                               int64_t context_window,
                                               int64_t reserved_output_tokens) {
  CompactionRunOptions out;
  out.keep_unread = trigger != CompactionTrigger::ContextOverflow;
  if (trigger == CompactionTrigger::Pressure && policy.retain_tail) {
    if (policy.retain_tokens.has_value()) {
      out.retain_tokens = std::max<int64_t>(0, *policy.retain_tokens);
    } else if (policy.retain_ratio.has_value() && context_window > 0) {
      const int64_t message_budget = std::max<int64_t>(0, context_window - std::max<int64_t>(0, reserved_output_tokens));
      out.retain_tokens = static_cast<int64_t>(std::floor(static_cast<double>(message_budget) * *policy.retain_ratio));
    }
  }
  out.quote_tokens = policy.retain_tail ? 0 : std::max<int64_t>(0, policy.quote_tokens);
  if (!policy.retain_tail && context_window > 0) {
    const int64_t scaled = static_cast<int64_t>(std::floor(static_cast<double>(context_window) * policy.quote_ratio));
    out.quote_tokens = std::min(out.quote_tokens, std::max<int64_t>(0, scaled));
  }
  out.quote_before_summary = policy.quote_before_summary;
  out.max_summary_omissions = std::max<int64_t>(0, policy.max_summary_omissions);
  out.include_failed_tool_calls = policy.include_failed_tool_calls;
  out.summary_tool_result_limits = CompactionToolResultLimits{
      policy.summary_limit_threshold_chars, policy.summary_limit_head_chars, policy.summary_limit_tail_chars};
  return out;
}

std::optional<CompactionSpec> resolveCompactionSpec(const compat::ResolvedCompactionPolicy& policy,
                                                    int64_t context_window,
                                                    int64_t reserved_output_tokens,
                                                    int64_t native_override_tokens,
                                                    CompactionSpecError* error) {
  constexpr std::string_view target_key = "route";
  auto fail = [&](std::string message) -> std::optional<CompactionSpec> {
    if (error) *error = {std::string(target_key), std::move(message)};
    return std::nullopt;
  };
  if (context_window <= 0) {
    return fail("compaction-basic: contextWindow must be a positive integer");
  }
  if (reserved_output_tokens < 0) {
    return fail("compaction-basic: reservedCompletionTokens must be a non-negative integer");
  }
  const int64_t pressure_budget = context_window - policy.headroom_tokens;
  if (pressure_budget <= 0) {
    return fail("compaction-basic: headroom tokens leave no pressure budget in the context window");
  }
  const int64_t formula = static_cast<int64_t>(std::floor(
      std::min(static_cast<double>(context_window) * policy.threshold_ratio,
               static_cast<double>(pressure_budget))));
  const int64_t threshold = (native_override_tokens > 0 && native_override_tokens < formula)
                                ? native_override_tokens
                                : formula;
  // 无显式摘要模型时，压力触发线处必须给同路由摘要留出最小输出空间
  if (policy.summarization_provider.empty()) {
    const int64_t summary_tokens = llm::fittedOutputCap(policy.max_tokens, context_window, threshold);
    if (summary_tokens < policy.min_summary_tokens) {
      return fail("compaction-basic: compaction at " + std::to_string(threshold) +
                  " tokens of the " + std::to_string(context_window) +
                  "-token context window leaves a summary at most " + std::to_string(summary_tokens) +
                  " output tokens, fewer than minSummaryTokens (" + std::to_string(policy.min_summary_tokens) +
                  "); raise headroomTokens, lower thresholdRatio, or lower minSummaryTokens");
    }
  }
  const int64_t message_budget = context_window - reserved_output_tokens;
  int64_t retain = 0;
  if (policy.retain_tail) {
    if (policy.retain_tokens.has_value()) {
      retain = std::max<int64_t>(0, *policy.retain_tokens);
    } else if (policy.retain_ratio.has_value()) {
      if (message_budget <= 0) {
        return fail("compaction-basic: reserved completion tokens leave no message budget for retainRatio");
      }
      retain = static_cast<int64_t>(std::floor(static_cast<double>(message_budget) * *policy.retain_ratio));
    }
    if (retain >= threshold) {
      return fail("compaction-basic: retainTokens must be less than threshold tokens");
    }
  }
  CompactionSpec out;
  out.context_window = context_window;
  out.message_budget_tokens = message_budget;
  out.threshold_tokens = threshold;
  out.retain_tokens = retain;
  out.quote_tokens = policy.retain_tail
                         ? 0
                         : std::min<int64_t>(std::max<int64_t>(0, policy.quote_tokens),
                                             std::max<int64_t>(0, static_cast<int64_t>(std::floor(
                                                                     static_cast<double>(context_window) * policy.quote_ratio))));
  return out;
}

namespace {

// 简洁语言无关的检查点压缩指令，复用前缀 KV Cache
inline constexpr const char* kCompactionInstruction =
    "You are performing a CONTEXT CHECKPOINT COMPACTION. Create a handoff summary for another LLM that will resume the task.\n\n"
    "Include:\n"
    "- Current progress and key decisions made\n"
    "- Important context, constraints, or user preferences\n"
    "- What remains to be done (clear next steps)\n"
    "- Any critical data, examples, or references needed to continue\n\n"
    "Be concise, structured, and focused on helping the next LLM seamlessly continue the work.\n\n"
    "- Output only the checkpoint text: do not call any tool.\n"
    "- If the conversation contains an earlier <compacted-summary> block, preserve facts that are still true and merge newer information into this summary instead of copying it forward.\n";

// O(N) 差分前缀和预计算切分平衡掩码：
// mask[cut_idx] == true 当且仅当没有任何一对 (assistant tool_call, tool_result) 跨越 cut_idx 两侧。
std::vector<uint8_t> computeBalancedSplitMask(const std::vector<SurfaceNode>& nodes, size_t first_idx) {
  const size_t n = nodes.size();
  std::vector<uint8_t> mask(n + 1, 0);
  if (n <= first_idx) return mask;

  std::unordered_map<std::string, size_t> call_pos;
  std::vector<int> diff(n + 2, 0);

  for (size_t i = first_idx; i < n; ++i) {
    const auto& m = nodes[i].message;
    if (m.role == llm::Message::Role::Assistant) {
      for (const auto& b : m.content) {
        if (b.type == llm::ContentBlock::Type::ToolCall && !b.tool_call_id.empty()) {
          call_pos[b.tool_call_id] = i;
        }
      }
    }
  }

  for (size_t j = first_idx; j < n; ++j) {
    const auto& m = nodes[j].message;
    if (m.role == llm::Message::Role::Tool && !m.tool_call_id.empty()) {
      auto it = call_pos.find(m.tool_call_id);
      if (it != call_pos.end() && it->second != j) {
        const size_t lo = std::min(it->second, j);
        const size_t hi = std::max(it->second, j);
        // 任何落在闭区间 [lo + 1 .. hi] 的切分点都会把调用与结果拆到两侧，标记禁止切分
        ++diff[lo + 1];
        --diff[hi + 1];
      }
    }
  }

  int active_crossings = 0;
  for (size_t cut = first_idx + 1; cut <= n; ++cut) {
    active_crossings += diff[cut];
    if (active_crossings == 0) mask[cut] = 1;
  }
  return mask;
}

// 路由按「最近成功应答 -> 最近 request/header -> fallback」解析；推理档位默认清空，具体继承在摘要请求组装时判定
llm::ModelSelection resolveSummarizerRoute(const std::vector<compat::SessionEvent>& events,
                                           const llm::ModelSelection& fallback) {
  llm::ModelSelection sel = fallback;
  sel.reasoning_effort.clear();
  for (auto it = events.rbegin(); it != events.rend(); ++it) {
    if (it->type == "assistant/message" && it->data.is_object() &&
        it->data.contains("message") && it->data["message"].is_object()) {
      const auto& msg = it->data["message"];
      if (msg.contains("source") && msg["source"].is_object()) {
        const std::string p = msg["source"].value("provider", std::string{});
        const std::string m = msg["source"].value("model", std::string{});
        if (!p.empty() && !m.empty()) {
          sel.provider = p;
          sel.model = m;
          return sel;
        }
      }
    }
  }
  if (auto header = resolveLatestRequestHeaderRoute(events); header.has_value()) {
    sel.provider = header->provider;
    sel.model = header->model;
  }
  return sel;
}

}  // namespace

std::string applySpillPolicy(std::string_view raw_output,
                             const compat::AttachmentStore& attachments,
                             const ContextGovConfig& cfg,
                             std::string_view tool_name,
                             size_t inline_image_count) {
  // read / read_file 工具已在执行层按行号与字节上限精确读取，免于二次 Spill 截断
  if (tool_name == "read" || tool_name == "read_file") {
    return std::string(raw_output);
  }
  // 伴随图片块按每张约 1200 tokens 计入内联预算，并预留提示头尾本身的 ~80 tokens
  const int64_t image_tokens = static_cast<int64_t>(inline_image_count) * 1200;
  const int64_t text_budget = std::max<int64_t>(512, cfg.max_inline_tool_tokens - image_tokens);
  if (llm::estimateTokens(raw_output) <= text_budget) {
    return std::string(raw_output);
  }

  const int64_t effective_text_budget = std::max<int64_t>(256, text_budget - 80);
  const size_t inline_cp_budget =
      static_cast<size_t>(std::max<int64_t>(512, effective_text_budget * 3));
  const size_t head_cp = (inline_cp_budget * 4) / 5;
  const size_t tail_cp = inline_cp_budget - head_cp;
  const auto sliced = utf::sliceHeadTailByCodePoints(raw_output, head_cp, tail_cp);

  auto spilled = attachments.writeSpill(raw_output);
  if (!spilled) {
    return sliced.head + "\n...[output truncated; spill write failed]";
  }

  std::string out = sliced.head;
  out.append("\n\n...[Output spilled to disk: ");
  out.append(utf::wideToUtf8(spilled.value().wstring()));
  out.append(" (total ");
  out.append(std::to_string(raw_output.size()));
  out.append(" bytes, ");
  out.append(std::to_string(sliced.omitted_codepoints));
  out.append(" characters omitted). Use `read` with `offset` and `limit` to inspect full output.]\n");
  if (!sliced.tail.empty()) {
    out.append("\n--- Tail preview ---\n");
    out.append(sliced.tail);
  }
  return out;
}

std::vector<compat::SessionEvent> buildToolResultPruneEvents(
    const std::vector<compat::SessionEvent>& existing_events,
    compat::SessionSeq next_seq,
    int64_t now_ms,
    const ContextGovConfig& cfg) {
  std::vector<compat::SessionEvent> out;
  auto nodes = buildSurfaceNodes(existing_events);
  if (nodes.empty()) return out;
  const CompactionToolResultLimits limits{
      static_cast<int64_t>(cfg.prune_threshold_chars),
      static_cast<int64_t>(cfg.prune_head_chars),
      static_cast<int64_t>(cfg.prune_tail_chars),
  };
  std::unordered_map<compat::SessionSeq, const compat::SessionEvent*> event_by_seq;
  event_by_seq.reserve(existing_events.size());
  for (const auto& ev : existing_events) event_by_seq[ev.seq] = &ev;
  for (const auto& n : nodes) {
    if (n.event_type != "tool/result" || n.message.content.empty()) continue;
    // 全 surface 的工具结果都参与（与上游 pruner 一致，不再保留尾部 4 节点）；跨文本块按总码点切并插入固定 marker。
    auto pruned = pruneToolResultContent(n.message.content, limits);
    if (!pruned.has_value()) continue;
    const int64_t shadowed_tokens = llm::estimateMessageTokens(n.message);

    compat::SessionEvent marker;
    marker.type = "compaction/prune";
    marker.seq = next_seq++;
    marker.time_ms = now_ms;
    marker.data = {
        {"shadowedRange", {{"start", n.seq}, {"end", n.seq}}},
        {"shadowedSeqs", nlohmann::json::array({n.seq})},
        {"shadowedTokenCount", shadowed_tokens},
    };
    out.push_back(std::move(marker));

    llm::Message updated = n.message;
    updated.content = std::move(*pruned);
    const nlohmann::json updated_msg_json = llm::messageToJson(updated);
    compat::SessionEvent rep;
    rep.type = "tool/result";
    rep.seq = next_seq++;
    rep.time_ms = now_ms;
    rep.surface_op = compat::SurfaceReplace{n.seq, n.seq};
    rep.source_event_seqs = {n.seq};
    auto orig_it = event_by_seq.find(n.seq);
    if (orig_it != event_by_seq.end() && orig_it->second->data.is_object()) {
      rep.data = orig_it->second->data;
      if (!rep.data.contains("message") || !rep.data["message"].is_object()) {
        rep.data["message"] = updated_msg_json;
      } else {
        rep.data["message"]["content"] = updated_msg_json["content"];
      }
    } else {
      rep.data = {
          {"turn", 1},
          {"step", 1},
          {"message", updated_msg_json},
      };
    }
    out.push_back(std::move(rep));
  }
  return out;
}

std::optional<CompactionRange> selectCompactionRange(
    const std::vector<compat::SessionEvent>& existing_events,
    const TokenMeasurement& measurement,
    int64_t retain_tokens,
    bool keep_unread) {
  const auto nodes = buildSurfaceNodes(existing_events);
  const auto& priced = measurement.nodes;
  if (nodes.empty() || nodes.size() != priced.size()) return std::nullopt;
  for (size_t i = 0; i < nodes.size(); ++i) {
    if (nodes[i].seq != priced[i].seq) return std::nullopt;
  }
  const size_t first_idx = nodes[0].event_type == "system/message" ? 1 : 0;
  if (first_idx >= nodes.size()) return std::nullopt;

  auto isAssistantReply = [&](size_t i) {
    return nodes[i].event_type == "assistant/message" && !nodes[i].message.content.empty();
  };
  auto isCheckpoint = [&](size_t i) {
    const auto& source = nodes[i].message.source;
    return nodes[i].event_type == "user/message" && source.is_object() && source.value("kind", std::string{}) == "compact-checkpoint";
  };
  // computeBalancedSplitMask 的 cut k 位于节点 k 之前；mask[cut]!=0 表示该切分无跨对工具调用。
  const auto balanced = computeBalancedSplitMask(nodes, first_idx);
  auto balancedAfter = [&](size_t idx) {
    const size_t cut = idx + 1;
    return cut <= first_idx || (cut < balanced.size() && balanced[cut] != 0);
  };

  std::optional<size_t> unread_idx;
  if (keep_unread) {
    std::optional<size_t> assistant_idx;
    std::optional<size_t> result_idx;
    for (size_t i = nodes.size(); i-- > 0;) {
      if (!result_idx.has_value() && nodes[i].event_type == "tool/result") result_idx = i;
      if (nodes[i].event_type == "assistant/message" && isAssistantReply(i)) { assistant_idx = i; break; }
    }
    if (assistant_idx.has_value() && result_idx.has_value() && *result_idx > *assistant_idx &&
        balancedAfter(*result_idx)) {
      unread_idx = assistant_idx;
    }
  }
  const size_t unread_boundary = unread_idx.value_or(nodes.size());
  size_t keep_from = nodes.size();
  int64_t retained = 0;
  const int64_t retain_target = std::max<int64_t>(0, retain_tokens);
  while (keep_from > first_idx && (keep_from > unread_boundary || retained < retain_target)) {
    --keep_from;
    retained += priced[keep_from].tokens;
  }
  while (keep_from > first_idx) {
    const size_t idx = keep_from - 1;
    const auto& node = nodes[idx];
    const bool answered = isAssistantReply(idx) || node.event_type == "tool/result" ||
                          (unread_idx.has_value() && keep_from == *unread_idx && !isCheckpoint(idx));
    if (answered && balancedAfter(idx)) break;
    --keep_from;
  }
  if (keep_from <= first_idx) return std::nullopt;

  CompactionRange out;
  out.start_idx = first_idx;
  out.end_idx = keep_from - 1;
  out.start_seq = nodes[out.start_idx].seq;
  out.end_seq = nodes[out.end_idx].seq;
  for (size_t i = out.start_idx; i <= out.end_idx; ++i) {
    out.shadowed_seqs.push_back(nodes[i].seq);
    out.shadowed_tokens += llm::estimateMessageTokens(nodes[i].message);
    out.route_tokens += priced[i].tokens;
  }
  return out;
}

std::vector<compat::SessionEvent> buildCompactionEvents(
    const std::vector<compat::SessionEvent>& existing_events,
    std::string_view summary_markdown,
    compat::SessionSeq next_seq,
    int64_t now_ms,
    const CompactionRunOptions& run_options,
    std::optional<int> open_turn,
    std::optional<std::string> source_command_id) {
  std::vector<compat::SessionEvent> out;
  const auto nodes = buildSurfaceNodes(existing_events);
  const auto measurement = measureConversationTokens(existing_events);
  const auto range = selectCompactionRange(existing_events, measurement, run_options.retain_tokens,
                                           run_options.keep_unread);
  if (!range.has_value()) return out;

  const std::string compaction_id = "cmp-" + crypto::randomUuidV4();
  const std::vector<compat::SessionSeq>& shadowed_seqs = range->shadowed_seqs;
  const int64_t shadowed_tokens = range->shadowed_tokens;
  const nlohmann::json turn_val = open_turn.has_value() ? nlohmann::json(*open_turn) : nlohmann::json(nullptr);
  const std::vector<llm::ContentBlock> summary_blocks = {
      {llm::ContentBlock::Type::Text, std::string(summary_markdown)},
  };
  std::vector<llm::Message> replaced_messages;
  for (size_t i = range->start_idx; i <= range->end_idx && i < nodes.size(); ++i) {
    if ((nodes[i].event_type == "system/message" || nodes[i].event_type == "developer/message" ||
         nodes[i].event_type == "assistant/message") && nodes[i].message.content.empty()) continue;
    replaced_messages.push_back(nodes[i].message);
  }
  auto quote = [&](int64_t budget) -> std::optional<std::string> {
    return buildRecentMessages(replaced_messages, budget,
        [](const llm::Message& message) { return llm::estimateMessageTokens(message); },
        [](const llm::ContentBlock& block) { return llm::fileHandleText(block, std::nullopt); },
        run_options.summary_tool_result_limits, run_options.include_failed_tool_calls);
  };
  auto recent = quote(std::max<int64_t>(0, run_options.quote_tokens));
  auto summary_content = buildFramedCheckpointBlocks(summary_blocks, recent, run_options.quote_before_summary,
                                                     run_options.include_failed_tool_calls);
  llm::Message checkpoint_msg;
  checkpoint_msg.role = llm::Message::Role::User;
  checkpoint_msg.source = {{"kind", "compact-checkpoint"}, {"compactionId", compaction_id}};
  if (source_command_id.has_value()) checkpoint_msg.source["sourceCommandId"] = *source_command_id;
  checkpoint_msg.content = std::move(summary_content);
  int64_t framed_tokens = llm::estimateMessageTokens(checkpoint_msg);
  if (recent.has_value() && framed_tokens >= range->route_tokens) {
    checkpoint_msg.content = buildFramedCheckpointBlocks(summary_blocks, std::nullopt, false,
                                                          run_options.include_failed_tool_calls);
    framed_tokens = llm::estimateMessageTokens(checkpoint_msg);
    const int64_t shorter_budget = (range->route_tokens - framed_tokens) / 2;
    if (shorter_budget > 0) {
      if (auto shorter = quote(shorter_budget); shorter.has_value()) {
        auto candidate_content = buildFramedCheckpointBlocks(summary_blocks, shorter,
                                                             run_options.quote_before_summary,
                                                             run_options.include_failed_tool_calls);
        llm::Message candidate = checkpoint_msg;
        candidate.content = std::move(candidate_content);
        if (llm::estimateMessageTokens(candidate) < range->route_tokens) checkpoint_msg = std::move(candidate);
      }
    }
  }
  if (llm::estimateMessageTokens(checkpoint_msg) >= range->route_tokens) return out;

  compat::SessionEvent c_start;
  c_start.type = "compaction/start";
  c_start.seq = next_seq++;
  const compat::SessionSeq start_ev_seq = c_start.seq;
  c_start.time_ms = now_ms;
  c_start.data = {{"compactionId", compaction_id}, {"turn", turn_val}};
  if (source_command_id.has_value()) c_start.data["sourceCommandId"] = *source_command_id;
  out.push_back(std::move(c_start));

  compat::SessionEvent c_sum;
  c_sum.type = "compaction/summary";
  c_sum.seq = next_seq++;
  const compat::SessionSeq summary_ev_seq = c_sum.seq;
  c_sum.time_ms = now_ms;
  c_sum.data = {
      {"compactionId", compaction_id},
      {"provider", "manual"},
      {"model", "manual"},
      {"summary", nlohmann::json::array({{{"type", "text"}, {"text", std::string(summary_markdown)}}})},
      {"shadowedRange", {{"start", range->start_seq}, {"end", range->end_seq}}},
      {"shadowedSeqs", shadowed_seqs},
      {"shadowedTokenCount", shadowed_tokens},
  };
  if (source_command_id.has_value()) c_sum.data["sourceCommandId"] = *source_command_id;
  out.push_back(std::move(c_sum));

  compat::SessionEvent rep;
  rep.type = "user/message";
  rep.seq = next_seq++;
  rep.time_ms = now_ms;
  rep.surface_op = compat::SurfaceReplace{range->start_seq, range->end_seq};
  rep.source_event_seqs.reserve(shadowed_seqs.size() + 2);
  rep.source_event_seqs.push_back(start_ev_seq);
  rep.source_event_seqs.push_back(summary_ev_seq);
  rep.source_event_seqs.insert(rep.source_event_seqs.end(), shadowed_seqs.begin(), shadowed_seqs.end());
  rep.data = llm::messageToJson(checkpoint_msg);
  out.push_back(std::move(rep));

  compat::SessionEvent c_end;
  c_end.type = "compaction/end";
  c_end.seq = next_seq++;
  c_end.time_ms = now_ms;
  c_end.data = {{"compactionId", compaction_id}, {"turn", turn_val}};
  if (source_command_id.has_value()) c_end.data["sourceCommandId"] = *source_command_id;
  out.push_back(std::move(c_end));
  return out;
}

// 倒序扫描检查是否存在未配对 compaction/end 的 compaction/start（越过 session/end-seed 即停止）
bool hasUnclosedCompactionStart(const std::vector<compat::SessionEvent>& events) noexcept {
  for (auto it = events.rbegin(); it != events.rend(); ++it) {
    if (it->type == "session/end-seed" || it->type == "compaction/end") {
      return false;
    }
    if (it->type == "compaction/start") {
      return true;
    }
  }
  return false;
}

Result<std::vector<compat::SessionEvent>> runStreamingLlmCompaction(
    const std::vector<compat::SessionEvent>& existing_events,
    const CompactionRange& span,
    const CompactionRunOptions& compaction_options,
    const std::shared_ptr<llm::ProviderRegistry>& providers,
    const llm::ModelSelection& fallback_selection,
    const std::vector<llm::ToolSchema>& active_tools,
    const compat::AttachmentStore* attachments,
    compat::SessionSeq next_seq,
    int64_t now_ms,
    std::optional<int> open_turn,
    std::optional<std::string> source_command_id,
    int64_t summary_max_tokens,
    std::stop_token stop,
    std::string_view session_id,
    std::string_view preset_compaction_id,
    bool emit_start_event,
    std::string_view focus_instructions,
    std::function<std::optional<std::vector<compat::SessionEvent>>()> on_image_offload,
    const ContextGovConfig* context_gov,
    const llm::ModelSelection* current_selection) {
  if (!providers) {
    return Error::make(ErrorDomain::Llm, "NO_PROVIDER_REGISTRY", "ProviderRegistry required for LLM compaction");
  }
  auto policyFor = [&](const llm::ModelSelection& sel) -> const compat::ResolvedCompactionPolicy* {
    if (!context_gov) return nullptr;
    return &resolveCompactionPolicy(*context_gov, sel.provider, sel.model);
  };
  llm::ModelSelection conversation_sel = resolveSummarizerRoute(existing_events, fallback_selection);
  conversation_sel.reasoning_effort.clear();
  const auto* conversation_policy = policyFor(conversation_sel);
  const bool explicit_summary_route = conversation_policy != nullptr &&
                                      !conversation_policy->summarization_provider.empty();
  llm::ModelSelection target_sel = conversation_sel;
  if (explicit_summary_route) {
    target_sel.provider = conversation_policy->summarization_provider;
    target_sel.model = conversation_policy->summarization_model;
  }
  llm::ModelSelection selected_selection = current_selection ? *current_selection : fallback_selection;
  selected_selection.reasoning_effort.clear();
  const auto latest_header = resolveLatestRequestHeaderRoute(existing_events);
  // 摘要目标与最新 request/header 同路由且模型支持该档位时继承其 reasoningEffort，否则不带
  auto summaryReasoningEffortFor = [&](const llm::ModelSelection& sel) -> std::string {
    if (!latest_header.has_value() || latest_header->reasoning_effort.empty() ||
        latest_header->provider != sel.provider || latest_header->model != sel.model) {
      return {};
    }
    const auto mdef = resolveRouteModelDefinition(*providers, sel.provider, sel.model);
    if (!mdef.has_value() || !mdef->has_reasoning_efforts) return {};
    for (const auto& [level, wire] : mdef->reasoning_efforts) {
      (void)wire;
      if (level == latest_header->reasoning_effort) return latest_header->reasoning_effort;
    }
    return {};
  };

  // 组装压缩指令正文：用户显式提供聚焦指令时清晰附加于标准检查点提示之后
  std::string instruction(kCompactionInstruction);
  std::string_view trimmed_focus = focus_instructions;
  while (!trimmed_focus.empty() &&
         (trimmed_focus.front() == ' ' || trimmed_focus.front() == '\t' ||
          trimmed_focus.front() == '\r' || trimmed_focus.front() == '\n')) {
    trimmed_focus.remove_prefix(1);
  }
  while (!trimmed_focus.empty() &&
         (trimmed_focus.back() == ' ' || trimmed_focus.back() == '\t' ||
          trimmed_focus.back() == '\r' || trimmed_focus.back() == '\n')) {
    trimmed_focus.remove_suffix(1);
  }
  if (!trimmed_focus.empty()) {
    instruction.append("\n\nAdditional focus instructions from the user:\n");
    instruction.append(trimmed_focus);
  }

  llm::GenerateRequest req;
  req.selection = target_sel;
  req.selection.temperature.reset();
  auto syncRequestSelection = [&]() {
    req.selection = target_sel;
    req.selection.temperature.reset();
    req.selection.reasoning_effort = summaryReasoningEffortFor(target_sel);
  };
  syncRequestSelection();
  req.tools = active_tools;
  req.deepseek_ext.is_compact = true;
  req.deepseek_ext.user_id = compat::resolveOrCreateHarnessUserId(compat::resolveDshHome());
  req.deepseek_ext.session_id = std::string(session_id);

  // 按当前工作事件视图组装复用前缀 KV Cache 的请求序列；遇 IMAGE_OFFLOAD_REQUIRED 卸载最早一批图片并刷新快照后重试
  std::optional<std::vector<compat::SessionEvent>> working_events;
  auto currentEvents = [&]() -> const std::vector<compat::SessionEvent>& {
    return working_events.has_value() ? *working_events : existing_events;
  };

  std::unordered_set<compat::SessionSeq> omitted_set(compaction_options.omitted_seqs.begin(),
                                                      compaction_options.omitted_seqs.end());
  std::optional<CompactionToolResultLimits> applied_tool_limits = compaction_options.tool_result_limits;
  bool tool_limit_retry_used = applied_tool_limits.has_value();
  int64_t omissions_left = std::max<int64_t>(0, compaction_options.max_summary_omissions);
  bool actual_tool_result_cut = false;
  auto rebuildMessages = [&]() -> Result<void> {
    actual_tool_result_cut = false;
    const auto nodes = buildSurfaceNodes(currentEvents());
    size_t start_idx = span.start_idx;
    size_t end_idx = span.end_idx;
    if (start_idx >= nodes.size() || end_idx >= nodes.size() || start_idx > end_idx ||
        nodes[start_idx].seq != span.start_seq || nodes[end_idx].seq != span.end_seq) {
      start_idx = nodes.size();
      end_idx = nodes.size();
      for (size_t i = 0; i < nodes.size(); ++i) {
        if (nodes[i].seq == span.start_seq) start_idx = i;
        if (nodes[i].seq == span.end_seq) end_idx = i;
      }
    }
    if (end_idx >= nodes.size() || start_idx > end_idx) {
      return Error::make(ErrorDomain::Internal, "INVALID_COMPACTION_SPAN", "Compaction span out of bounds");
    }
    req.messages.clear();
    if (!nodes.empty() && nodes[0].event_type == "system/message" && !nodes[0].message.content.empty()) {
      req.messages.push_back(nodes[0].message);
    }
    const size_t region_start = req.messages.size();
    for (size_t i = start_idx; i <= end_idx; ++i) {
      if (omitted_set.contains(nodes[i].seq)) continue;
      if ((nodes[i].event_type == "system/message" ||
           nodes[i].event_type == "developer/message" ||
           nodes[i].event_type == "assistant/message") &&
          nodes[i].message.content.empty()) {
        continue;
      }
      llm::Message message = nodes[i].message;
      if (nodes[i].event_type == "tool/result" && applied_tool_limits.has_value()) {
        if (auto cut = pruneToolResultContent(message.content, *applied_tool_limits); cut.has_value()) {
          message.content = std::move(*cut);
          actual_tool_result_cut = true;
        }
      }
      req.messages.push_back(std::move(message));
    }
    if (!omitted_set.empty() &&
        (req.messages.size() == region_start || req.messages[region_start].role != llm::Message::Role::User)) {
      llm::Message note;
      note.role = llm::Message::Role::User;
      note.content.push_back({llm::ContentBlock::Type::Text, "[... earlier messages omitted ...]"});
      req.messages.insert(req.messages.begin() + static_cast<std::ptrdiff_t>(region_start), std::move(note));
    }
    if (attachments != nullptr && !providers->hasAttachmentStore()) {
      for (auto& m : req.messages) {
        for (auto& b : m.content) {
          if (b.type == llm::ContentBlock::Type::Image && !b.image_offloaded &&
              b.text.empty() && !b.image_hash.empty()) {
            if (auto bytes = attachments->getBytes(b.image_hash)) {
              b.text = crypto::toBase64(bytes.value());
            }
          }
        }
      }
    }

    llm::Message directive;
    directive.role = llm::Message::Role::User;
    directive.content.push_back({llm::ContentBlock::Type::Text, instruction});
    req.messages.push_back(std::move(directive));
    return Result<void>::success();
  };

  // 尺寸失败缩容：从最旧可选节点开始省略，保持工具对平衡并最多省略 maxSummaryOmissions 次。
  auto tryOmitOldest = [&](int64_t limit_tokens) -> bool {
    const auto nodes = buildSurfaceNodes(currentEvents());
    size_t start_idx = span.start_idx;
    size_t end_idx = span.end_idx;
    if (start_idx >= nodes.size() || end_idx >= nodes.size() || start_idx > end_idx ||
        nodes[start_idx].seq != span.start_seq || nodes[end_idx].seq != span.end_seq) {
      start_idx = nodes.size();
      end_idx = nodes.size();
      for (size_t i = 0; i < nodes.size(); ++i) {
        if (nodes[i].seq == span.start_seq) start_idx = i;
        if (nodes[i].seq == span.end_seq) end_idx = i;
      }
    }
    if (start_idx >= nodes.size() || end_idx >= nodes.size() || start_idx >= end_idx) return false;
    auto is_checkpoint = [](const SurfaceNode& n) {
      return n.event_type == "user/message" && n.message.source.is_object() &&
             n.message.source.value("kind", std::string{}) == "compact-checkpoint";
    };
    const size_t count = end_idx - start_idx + 1;
    const size_t lead = is_checkpoint(nodes[start_idx]) ? 1 : 0;
    if (lead >= count) return false;
    const auto balanced = computeBalancedSplitMask(nodes, start_idx);
    auto count_omitted = [&](const std::unordered_set<compat::SessionSeq>& set) {
      size_t total = 0;
      for (size_t k = start_idx; k <= end_idx; ++k) {
        if (set.contains(nodes[k].seq)) ++total;
      }
      return total;
    };
    const size_t before_count = count_omitted(omitted_set);
    const auto saved = omitted_set;
    for (size_t keep_rel = lead + 1; keep_rel < count; ++keep_rel) {
      const size_t cut = start_idx + keep_rel;
      if (cut >= balanced.size() || balanced[cut] == 0) continue;
      auto candidate = saved;
      for (size_t k = start_idx + lead; k < start_idx + keep_rel; ++k) candidate.insert(nodes[k].seq);
      if (count_omitted(candidate) <= before_count) continue;
      omitted_set = std::move(candidate);
      if (auto rb = rebuildMessages(); !rb) {
        omitted_set = saved;
        (void)rebuildMessages();
        return false;
      }
      if (llm::estimateRequestInputTokens(req) <= limit_tokens) return true;
    }
    omitted_set = saved;
    (void)rebuildMessages();
    return false;
  };

  const int64_t start_ts = now_ms > 0 ? now_ms : nowEpochMs();
  llm::AssistantStreamAccumulator acc;
  constexpr int kMaxImageOffloadRetries = 2;
  int image_offload_retries = 0;
  bool trying_selected_model = false;
  Error route_failure;
  for (;;) {
    auto provider = providers->find(target_sel.provider);
    if (!provider) {
      if (!explicit_summary_route && !trying_selected_model &&
          (target_sel.provider != selected_selection.provider || target_sel.model != selected_selection.model)) {
        target_sel = selected_selection;
        trying_selected_model = true;
        syncRequestSelection();
        continue;
      }
      return Error::make(ErrorDomain::Llm, "SUMMARIZER_PROVIDER_NOT_FOUND",
                         "Summarizer provider route not found: " + target_sel.provider);
    }
    const auto* attempt_policy = (explicit_summary_route && !trying_selected_model)
                                     ? conversation_policy
                                     : policyFor(target_sel);
    const int64_t cap_base = attempt_policy ? attempt_policy->max_tokens
                                            : std::max<int64_t>(512, summary_max_tokens);
    const int64_t min_summary = attempt_policy ? attempt_policy->min_summary_tokens : 0;
    const int64_t target_window = resolveRouteContextWindow(*providers, target_sel.provider, target_sel.model);
    syncRequestSelection();
    bool route_done = false;
    bool need_model_fallback = false;

    for (;;) {
      if (stop.stop_requested()) {
        return Error::make(ErrorDomain::Cancelled, "CANCELLED", "Summary cancelled");
      }
      if (auto rb = rebuildMessages(); !rb) return rb.error();
      const int64_t instruction_tokens = req.messages.empty() ? 0 : llm::estimateMessageInputTokens(req.messages.back());
      const int64_t total_input = llm::estimateRequestInputTokens(req);
      const int64_t input_without_instruction = std::max<int64_t>(0, total_input - instruction_tokens);
      int64_t fitted_cap = cap_base;
      Error size_failure;
      int64_t size_limit_tokens = -1;
      bool is_size_failure = false;
      if (target_window > 0) {
        fitted_cap = llm::fittedOutputCap(cap_base, target_window, total_input);
        if (fitted_cap < min_summary || fitted_cap <= 0) {
          is_size_failure = true;
          size_limit_tokens = llm::inputBudget(min_summary, target_window);
          size_failure = Error::make(
              ErrorDomain::Llm, "COMPACTION_SUMMARY_TOO_LARGE",
              "summarization input of about " + std::to_string(input_without_instruction) +
                  " tokens leaves fewer than " + std::to_string(min_summary) +
                  " output tokens in the " + std::to_string(target_window) +
                  "-token context window of " + target_sel.provider + "/" + target_sel.model);
        }
      }
      if (!is_size_failure) {
        req.selection.max_tokens = static_cast<int>(std::max<int64_t>(0, std::min<int64_t>(
            fitted_cap, static_cast<int64_t>(std::numeric_limits<int>::max()))));
        acc = llm::AssistantStreamAccumulator{};
        auto gen_res = provider->generateStream(
            req,
            [&](const llm::StreamChunk& chunk) { acc.push(chunk); },
            stop);
        if (gen_res) {
          if (stop.stop_requested()) {
            return Error::make(ErrorDomain::Cancelled, "CANCELLED", "Summary cancelled");
          }
          if (acc.finishReason() == "max_tokens" || acc.finishReason() == "length") {
            route_failure = Error::make(ErrorDomain::Llm, "COMPACTION_TRUNCATED",
                                        "Compaction summary hit max_tokens and was truncated");
            need_model_fallback = true;
            break;
          }
          route_done = true;
          break;
        }
        const Error err = gen_res.error();
        if (stop.stop_requested() || err.domain == ErrorDomain::Cancelled) {
          route_failure = err.domain == ErrorDomain::Cancelled
                              ? err
                              : Error::make(ErrorDomain::Cancelled, "CANCELLED", "Summary cancelled");
          need_model_fallback = false;
          break;
        }
        if (err.code == "IMAGE_OFFLOAD_REQUIRED" && on_image_offload &&
            image_offload_retries < kMaxImageOffloadRetries) {
          if (auto refreshed = on_image_offload(); refreshed.has_value()) {
            working_events = std::move(*refreshed);
            ++image_offload_retries;
            continue;
          }
        }
        if (err.code == "CONTEXT_WINDOW_EXCEEDED" || isContextOverflowError(err)) {
          is_size_failure = true;
          size_limit_tokens = input_without_instruction / 2 + instruction_tokens;
          size_failure = err;
        } else if (err.code == "IMAGE_OFFLOAD_REQUIRED") {
          route_failure = err;
          need_model_fallback = false;
          break;
        } else {
          route_failure = err;
          need_model_fallback = true;
          break;
        }
      }
      // 先以 summaryToolResultLimits 对请求内长工具结果裁中段重试一次，再逐次省略最旧节点。
      if (!tool_limit_retry_used) {
        tool_limit_retry_used = true;
        const auto saved_limits = applied_tool_limits;
        applied_tool_limits = compaction_options.summary_tool_result_limits;
        if (auto rb = rebuildMessages(); !rb) return rb.error();
        if (llm::estimateRequestInputTokens(req) < total_input) continue;
        applied_tool_limits = saved_limits;
        if (auto rb = rebuildMessages(); !rb) return rb.error();
      }
      if (omissions_left > 0) {
        --omissions_left;
        if (tryOmitOldest(size_limit_tokens)) continue;
      }
      route_failure = size_failure;
      need_model_fallback = false;
      break;
    }
    if (route_done) break;
    if (need_model_fallback && !stop.stop_requested() && !explicit_summary_route && !trying_selected_model &&
        (target_sel.provider != selected_selection.provider || target_sel.model != selected_selection.model)) {
      target_sel = selected_selection;
      trying_selected_model = true;
      syncRequestSelection();
      continue;
    }
    return route_failure;
  }

  const int64_t done_ts = now_ms > 0 ? now_ms : nowEpochMs();
  // 若摘要因 max_tokens/length 截断则视为不完整检查点，拒收以防损毁上下文
  if (acc.finishReason() == "max_tokens" || acc.finishReason() == "length") {
    return Error::make(ErrorDomain::Llm, "COMPACTION_TRUNCATED",
                       "Compaction summary hit max_tokens and was truncated");
  }

  const auto raw_blocks = acc.assembledBlocks();
  std::vector<llm::ContentBlock> text_blocks;
  nlohmann::json summary_json = nlohmann::json::array();
  nlohmann::json raw_json = nlohmann::json::array();
  bool has_non_empty_text = false;

  for (const auto& b : raw_blocks) {
    if (b.type == llm::ContentBlock::Type::Text) {
      raw_json.push_back({{"type", "text"}, {"text", b.text}});
      if (!b.text.empty()) {
        text_blocks.push_back(b);
        summary_json.push_back({{"type", "text"}, {"text", b.text}});
        for (char c : b.text) {
          if (c != ' ' && c != '\t' && c != '\r' && c != '\n') {
            has_non_empty_text = true;
            break;
          }
        }
      }
    } else if (b.type == llm::ContentBlock::Type::Reasoning) {
      nlohmann::json rj = {{"type", "reasoning"}, {"text", b.text}};
      if (!b.signature.empty()) rj["signature"] = b.signature;
      raw_json.push_back(std::move(rj));
    }
  }

  if (!has_non_empty_text) {
    return Error::make(ErrorDomain::Llm, "EMPTY_COMPACTION_SUMMARY",
                       "Summarization produced no non-empty text summary");
  }

  const std::string compaction_id =
      preset_compaction_id.empty() ? ("cmp-" + crypto::randomUuidV4()) : std::string(preset_compaction_id);
  llm::Message checkpoint_msg;
  checkpoint_msg.role = llm::Message::Role::User;
  checkpoint_msg.source = {{"kind", "compact-checkpoint"}, {"compactionId", compaction_id}};
  if (source_command_id.has_value()) checkpoint_msg.source["sourceCommandId"] = *source_command_id;

  // 引用记录被替换区间尾部的整段步骤；按路由价预算整体取，预算不足时回退无引用再试“剩余空间一半”。
  std::vector<llm::Message> replaced_messages;
  {
    const auto nodes = buildSurfaceNodes(currentEvents());
    for (size_t i = span.start_idx; i < nodes.size() && i <= span.end_idx; ++i) {
      if ((nodes[i].event_type == "system/message" ||
           nodes[i].event_type == "developer/message" ||
           nodes[i].event_type == "assistant/message") &&
          nodes[i].message.content.empty()) {
        continue;
      }
      replaced_messages.push_back(nodes[i].message);
    }
  }
  auto framed = buildBudgetedCheckpointFrame(
      text_blocks, replaced_messages, compaction_options.quote_tokens,
      compaction_options.quote_before_summary, compaction_options.include_failed_tool_calls,
      compaction_options.summary_tool_result_limits, span.route_tokens,
      compaction_options.checkpoint_limit_tokens,
      [](const llm::Message& message) { return llm::estimateMessageTokens(message); },
      [](const llm::ContentBlock& block) { return llm::fileHandleText(block, std::nullopt); });
  checkpoint_msg.content = std::move(framed.blocks);
  if (!framed.shrunk) {
    return Error::make(ErrorDomain::Llm, "COMPACTION_NO_SHRINK",
                       "Compaction summary (" + std::to_string(framed.tokens) +
                           " tokens) did not shrink shadowed region (" +
                           std::to_string(span.route_tokens) + " tokens)");
  }

  const nlohmann::json turn_val = open_turn.has_value() ? nlohmann::json(*open_turn) : nlohmann::json(nullptr);
  std::vector<compat::SessionEvent> out;
  out.reserve(emit_start_event ? 4 : 3);

  std::optional<compat::SessionSeq> start_ev_seq;
  if (emit_start_event) {
    compat::SessionEvent c_start;
    c_start.type = "compaction/start";
    c_start.seq = next_seq++;
    c_start.time_ms = start_ts;
    c_start.data = {{"compactionId", compaction_id}, {"turn", turn_val}};
    if (source_command_id.has_value()) c_start.data["sourceCommandId"] = *source_command_id;
    start_ev_seq = c_start.seq;
    out.push_back(std::move(c_start));
  } else {
    // 优先从事件流中定位本次 compaction/start 的真实 seq，未包含时回退为紧邻前序 next_seq - 1
    const auto& evs = currentEvents();
    for (auto it = evs.rbegin(); it != evs.rend(); ++it) {
      if (it->type == "session/end-seed") break;
      if (it->type == "compaction/start") {
        if (preset_compaction_id.empty() ||
            (it->data.is_object() &&
             it->data.value("compactionId", std::string{}) == preset_compaction_id)) {
          start_ev_seq = it->seq;
          break;
        }
      }
    }
    if (!start_ev_seq.has_value() && next_seq > 0) {
      start_ev_seq = next_seq - 1;
    }
  }

  compat::SessionEvent c_sum;
  c_sum.type = "compaction/summary";
  c_sum.seq = next_seq++;
  const compat::SessionSeq summary_ev_seq = c_sum.seq;
  c_sum.time_ms = done_ts;
  c_sum.data = {
      {"compactionId", compaction_id},
      {"summary", std::move(summary_json)},
      {"rawOutput", std::move(raw_json)},
      {"llmStreamCall", true},
      {"provider", req.selection.provider},
      {"model", req.selection.model},
      {"maxTokens", req.selection.max_tokens},
      {"shadowedRange", {{"start", span.start_seq}, {"end", span.end_seq}}},
      {"shadowedSeqs", span.shadowed_seqs},
      {"shadowedTokenCount", span.shadowed_tokens},
  };
  if (acc.usage().has_value()) {
    c_sum.data["usage"] = llm::usageToJson(*acc.usage());
  }
  if (source_command_id.has_value()) c_sum.data["sourceCommandId"] = *source_command_id;
  // 仅在省略/截断实际发生时写入；omittedSeqs 为 shadowedSeqs 子集，toolResultLimits 为实际截断所用限额。
  std::vector<compat::SessionSeq> actual_omitted_seqs;
  for (const auto seq : span.shadowed_seqs) {
    if (omitted_set.contains(seq)) actual_omitted_seqs.push_back(seq);
  }
  if (!actual_omitted_seqs.empty()) c_sum.data["omittedSeqs"] = actual_omitted_seqs;
  if (applied_tool_limits.has_value() && actual_tool_result_cut) {
    c_sum.data["toolResultLimits"] = {
        {"thresholdChars", applied_tool_limits->threshold_chars},
        {"headChars", applied_tool_limits->head_chars},
        {"tailChars", applied_tool_limits->tail_chars},
    };
  }
  out.push_back(std::move(c_sum));

  compat::SessionEvent rep;
  rep.type = "user/message";
  rep.seq = next_seq++;
  rep.time_ms = done_ts;
  rep.surface_op = compat::SurfaceReplace{span.start_seq, span.end_seq};
  // sourceEventSeqs 按 [start_seq, summary_seq, ...shadowed_seqs] 顺序记录完整来源
  rep.source_event_seqs.reserve(span.shadowed_seqs.size() + 2);
  if (start_ev_seq.has_value()) {
    rep.source_event_seqs.push_back(*start_ev_seq);
  }
  if (emit_start_event || summary_ev_seq > 0 || start_ev_seq.has_value()) {
    rep.source_event_seqs.push_back(summary_ev_seq);
  }
  rep.source_event_seqs.insert(
      rep.source_event_seqs.end(), span.shadowed_seqs.begin(), span.shadowed_seqs.end());
  rep.data = llm::messageToJson(checkpoint_msg);
  out.push_back(std::move(rep));

  compat::SessionEvent c_end;
  c_end.type = "compaction/end";
  c_end.seq = next_seq++;
  c_end.time_ms = done_ts;
  c_end.data = {{"compactionId", compaction_id}, {"turn", turn_val}};
  if (source_command_id.has_value()) c_end.data["sourceCommandId"] = *source_command_id;
  out.push_back(std::move(c_end));

  DSH_LOG_INFO("agent", "Completed streaming LLM compaction id=" + compaction_id +
                            " shadowed_nodes=" + std::to_string(span.shadowed_seqs.size()) +
                            " shadowed_tokens=" + std::to_string(span.shadowed_tokens));
  return out;
}

int64_t estimateSurfaceTokens(const std::vector<compat::SessionEvent>& events) {
  return measureConversationTokens(events).total_tokens;
}

}  // namespace dsh::agent
