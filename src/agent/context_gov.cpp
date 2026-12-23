#include "agent/context_gov.h"

#include "agent/surface.h"
#include "agent/token_meter.h"
#include "base/crypto.h"
#include "base/log.h"
#include "base/time_utils.h"
#include "base/utf.h"
#include "compat/ds_session_log_slice.h"
#include "compat/paths.h"

#include <algorithm>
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

inline constexpr const char* kCheckpointPreamble =
    "This is an automatically generated checkpoint condensing an earlier span of the conversation to free up context. "
    "Treat the captured context as established background and build on it without restating it. "
    "Continue the task directly from the messages that follow, without acknowledging this checkpoint.";

std::vector<llm::ContentBlock> buildFramedCheckpointBlocks(const std::vector<llm::ContentBlock>& summary_blocks) {
  std::vector<llm::ContentBlock> out;
  out.reserve(summary_blocks.size() + 2);
  out.push_back({llm::ContentBlock::Type::Text, std::string(kCheckpointPreamble) + "\n\n<compacted-summary>"});
  for (const auto& b : summary_blocks) {
    if (b.type == llm::ContentBlock::Type::Text && !b.text.empty()) {
      out.push_back({llm::ContentBlock::Type::Text, b.text});
    }
  }
  out.push_back({llm::ContentBlock::Type::Text, "</compacted-summary>"});
  return out;
}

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

// 按「最近成功应答路由 -> 最近 request/header 路由 -> fallback」解析摘要目标，默认清空 reasoning_effort 以降低摘要延迟与成本
llm::ModelSelection resolveSummarizerRoute(const std::vector<compat::SessionEvent>& events,
                                           const llm::ModelSelection& fallback) {
  std::string header_provider;
  std::string header_model;
  for (auto it = events.rbegin(); it != events.rend(); ++it) {
    if (it->type == "request/header" && it->data.is_object() &&
        it->data.contains("header") && it->data["header"].is_object()) {
      const auto& hdr = it->data["header"];
      const auto& cfg = (hdr.contains("config") && hdr["config"].is_object()) ? hdr["config"] : hdr;
      const std::string p = cfg.value("provider", std::string{});
      const std::string m = cfg.value("model", std::string{});
      if (!p.empty() && !m.empty()) {
        header_provider = p;
        header_model = m;
        break;
      }
    }
  }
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
  if (!header_provider.empty() && !header_model.empty()) {
    sel.provider = header_provider;
    sel.model = header_model;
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
  // 溢出恢复模式（retain_recent_tokens == 0）允许裁剪全部 tool/result，常规压力保留尾部 4 条节点
  const size_t keep_tail = (cfg.retain_recent_tokens <= 0) ? 0 : 4;
  if (nodes.size() <= keep_tail) return out;

  std::unordered_map<compat::SessionSeq, const compat::SessionEvent*> event_by_seq;
  event_by_seq.reserve(existing_events.size());
  for (const auto& ev : existing_events) {
    event_by_seq[ev.seq] = &ev;
  }

  const size_t limit = nodes.size() - keep_tail;
  for (size_t i = 0; i < limit; ++i) {
    const auto& n = nodes[i];
    if (n.event_type != "tool/result" || n.message.content.empty()) continue;

    size_t total_cp = 0;
    for (const auto& blk : n.message.content) {
      if (blk.type == llm::ContentBlock::Type::Text) {
        total_cp += utf::countCodePoints(blk.text);
      }
    }
    if (total_cp <= cfg.prune_threshold_chars) continue;

    // 按 Unicode 码点安全切分超预算文本块，保留非文本块原位顺序
    std::vector<llm::ContentBlock> new_blocks;
    new_blocks.reserve(n.message.content.size());
    bool changed = false;
    for (const auto& blk : n.message.content) {
      if (blk.type == llm::ContentBlock::Type::Text) {
        const auto s = utf::sliceHeadTailByCodePoints(blk.text, cfg.prune_head_chars, cfg.prune_tail_chars);
        if (s.omitted_codepoints > 0) {
          std::string pruned = s.head;
          pruned.append("\n\n[... ");
          pruned.append(std::to_string(s.omitted_codepoints));
          pruned.append(" characters omitted during context pruning ...]\n\n");
          pruned.append(s.tail);
          new_blocks.push_back({llm::ContentBlock::Type::Text, std::move(pruned)});
          changed = true;
          continue;
        }
      }
      new_blocks.push_back(blk);
    }
    if (!changed) continue;

    const int64_t shadowed_tokens = llm::estimateMessageTokens(n.message);

    // 1) 严格在 SurfaceReplace 前紧邻写入 V4 标准 compaction/prune 计价事件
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

    // 2) 完整保留原 tool/result 的 turn/step/meta/error 与消息身份，仅替换 content
    llm::Message updated = n.message;
    updated.content = std::move(new_blocks);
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

std::optional<BalancedCompactionSpan> findBalancedCompactionSpan(
    const std::vector<compat::SessionEvent>& existing_events,
    int64_t retain_tokens) {
  const auto nodes = buildSurfaceNodes(existing_events);
  if (nodes.empty()) return std::nullopt;

  const size_t first_idx = (nodes[0].event_type == "system/message") ? 1 : 0;
  if (nodes.size() <= first_idx + 1) return std::nullopt;

  std::vector<int64_t> node_tokens(nodes.size(), 0);
  for (size_t i = 0; i < nodes.size(); ++i) {
    node_tokens[i] = llm::estimateMessageTokens(nodes[i].message);
  }

  const auto balanced = computeBalancedSplitMask(nodes, first_idx);
  int64_t acc = 0;
  size_t keep_from_idx = nodes.size();
  if (retain_tokens > 0) {
    for (size_t i = nodes.size(); i > first_idx; --i) {
      const size_t idx = i - 1;
      acc += node_tokens[idx];
      keep_from_idx = idx;
      if (acc >= retain_tokens) break;
    }
  }
  if (keep_from_idx <= first_idx) {
    // 若单轮超大历史导致 retain_tokens 覆盖全部节点，尝试至少保留最后一条平衡尾部，或在溢出时压缩全段对话
    keep_from_idx = nodes.size();
    for (size_t probe = nodes.size() - 1; probe > first_idx; --probe) {
      if (balanced[probe]) {
        keep_from_idx = probe;
        break;
      }
    }
  }

  while (keep_from_idx > first_idx && !balanced[keep_from_idx]) {
    --keep_from_idx;
  }
  if (keep_from_idx <= first_idx) {
    if (retain_tokens <= 0 && balanced[nodes.size()]) {
      keep_from_idx = nodes.size();
    } else {
      return std::nullopt;
    }
  }

  BalancedCompactionSpan span;
  span.start_idx = first_idx;
  span.end_idx = keep_from_idx - 1;
  span.start_seq = nodes[span.start_idx].seq;
  span.end_seq = nodes[span.end_idx].seq;
  for (size_t i = span.start_idx; i <= span.end_idx; ++i) {
    span.shadowed_seqs.push_back(nodes[i].seq);
    span.shadowed_tokens += node_tokens[i];
  }
  return span;
}

std::vector<compat::SessionEvent> buildCompactionEvents(
    const std::vector<compat::SessionEvent>& existing_events,
    std::string_view summary_markdown,
    compat::SessionSeq next_seq,
    int64_t now_ms,
    size_t keep_recent_surface_nodes,
    std::optional<int> open_turn,
    std::optional<std::string> source_command_id) {
  std::vector<compat::SessionEvent> out;
  const auto nodes = buildSurfaceNodes(existing_events);
  const size_t first_idx = (!nodes.empty() && nodes[0].event_type == "system/message") ? 1 : 0;
  if (nodes.size() <= first_idx + keep_recent_surface_nodes) return out;

  const auto balanced = computeBalancedSplitMask(nodes, first_idx);
  size_t keep_from = nodes.size() - keep_recent_surface_nodes;
  while (keep_from > first_idx && !balanced[keep_from]) {
    --keep_from;
  }
  if (keep_from <= first_idx) return out;

  const size_t end_idx = keep_from - 1;
  const compat::SessionSeq start_seq = nodes[first_idx].seq;
  const compat::SessionSeq end_seq = nodes[end_idx].seq;
  const std::string compaction_id = "cmp-" + crypto::randomUuidV4();

  std::vector<compat::SessionSeq> shadowed_seqs;
  int64_t shadowed_tokens = 0;
  for (size_t i = first_idx; i <= end_idx; ++i) {
    shadowed_seqs.push_back(nodes[i].seq);
    shadowed_tokens += llm::estimateMessageTokens(nodes[i].message);
  }

  const nlohmann::json turn_val = open_turn.has_value() ? nlohmann::json(*open_turn) : nlohmann::json(nullptr);
  const std::vector<llm::ContentBlock> summary_blocks = {
      {llm::ContentBlock::Type::Text, std::string(summary_markdown)},
  };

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
      {"shadowedRange", {{"start", start_seq}, {"end", end_seq}}},
      {"shadowedSeqs", shadowed_seqs},
      {"shadowedTokenCount", shadowed_tokens},
  };
  if (source_command_id.has_value()) c_sum.data["sourceCommandId"] = *source_command_id;
  out.push_back(std::move(c_sum));

  llm::Message checkpoint_msg;
  checkpoint_msg.role = llm::Message::Role::User;
  checkpoint_msg.source = {{"kind", "compact-checkpoint"}, {"compactionId", compaction_id}};
  if (source_command_id.has_value()) checkpoint_msg.source["sourceCommandId"] = *source_command_id;
  checkpoint_msg.content = buildFramedCheckpointBlocks(summary_blocks);

  compat::SessionEvent rep;
  rep.type = "user/message";
  rep.seq = next_seq++;
  rep.time_ms = now_ms;
  rep.surface_op = compat::SurfaceReplace{start_seq, end_seq};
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
    const BalancedCompactionSpan& span,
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
    std::function<std::optional<std::vector<compat::SessionEvent>>()> on_image_offload) {
  if (!providers) {
    return Error::make(ErrorDomain::Llm, "NO_PROVIDER_REGISTRY", "ProviderRegistry required for LLM compaction");
  }
  llm::ModelSelection target_sel = resolveSummarizerRoute(existing_events, fallback_selection);
  auto provider = providers->find(target_sel.provider);
  if (!provider) {
    target_sel = fallback_selection;
    target_sel.reasoning_effort.clear();
    provider = providers->find(target_sel.provider);
  }
  if (!provider) {
    return Error::make(ErrorDomain::Llm, "SUMMARIZER_PROVIDER_NOT_FOUND",
                       "Summarizer provider route not found: " + target_sel.provider);
  }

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
  int64_t eff_max_tokens = std::max<int64_t>(512, summary_max_tokens);
  if (auto mdef = providers->findModelDefinition(target_sel.provider, target_sel.model);
      mdef && mdef->max_tokens > 0 && eff_max_tokens > mdef->max_tokens) {
    eff_max_tokens = mdef->max_tokens;
  }
  req.selection.max_tokens = eff_max_tokens;
  req.selection.temperature.reset();
  req.tools = active_tools;
  req.deepseek_ext.is_compact = true;
  req.deepseek_ext.user_id = compat::resolveOrCreateHarnessUserId(compat::resolveDshHome());
  req.deepseek_ext.session_id = std::string(session_id);

  // 按当前工作事件视图组装复用前缀 KV Cache 的请求序列；遇 IMAGE_OFFLOAD_REQUIRED 卸载最早一批图片并刷新快照后重试
  std::optional<std::vector<compat::SessionEvent>> working_events;
  auto currentEvents = [&]() -> const std::vector<compat::SessionEvent>& {
    return working_events.has_value() ? *working_events : existing_events;
  };

  auto rebuildMessages = [&]() -> Result<void> {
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
    for (size_t i = start_idx; i <= end_idx; ++i) {
      if ((nodes[i].event_type == "system/message" ||
           nodes[i].event_type == "developer/message" ||
           nodes[i].event_type == "assistant/message") &&
          nodes[i].message.content.empty()) {
        continue;
      }
      req.messages.push_back(nodes[i].message);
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

  const int64_t start_ts = now_ms > 0 ? now_ms : nowEpochMs();
  llm::AssistantStreamAccumulator acc;
  constexpr int kMaxImageOffloadRetries = 2;
  for (int offload_retry = 0;; ++offload_retry) {
    if (auto rb = rebuildMessages(); !rb) {
      return rb.error();
    }
    acc = llm::AssistantStreamAccumulator{};
    auto gen_res = provider->generateStream(
        req,
        [&](const llm::StreamChunk& chunk) { acc.push(chunk); },
        stop);
    if (gen_res) {
      break;
    }
    if (gen_res.error().code == "IMAGE_OFFLOAD_REQUIRED" &&
        on_image_offload && offload_retry < kMaxImageOffloadRetries) {
      if (auto refreshed = on_image_offload(); refreshed.has_value()) {
        working_events = std::move(*refreshed);
        continue;
      }
    }
    return gen_res.error();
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
  checkpoint_msg.content = buildFramedCheckpointBlocks(text_blocks);

  // 提交前校验框架化摘要 token 数必须严格小于被遮蔽区间 token 数，防止“越压越大”
  const int64_t framed_summary_tokens = llm::estimateMessageTokens(checkpoint_msg);
  if (span.shadowed_tokens > 0 && framed_summary_tokens >= span.shadowed_tokens) {
    return Error::make(ErrorDomain::Llm, "COMPACTION_NO_SHRINK",
                       "Compaction summary (" + std::to_string(framed_summary_tokens) +
                           " tokens) did not shrink shadowed region (" +
                           std::to_string(span.shadowed_tokens) + " tokens)");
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
