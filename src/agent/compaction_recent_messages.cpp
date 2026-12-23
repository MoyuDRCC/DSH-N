#include "agent/compaction_recent_messages.h"

#include "base/utf.h"

#include <algorithm>
#include <limits>
#include <unordered_map>

namespace dsh::agent {

namespace {

std::string trimmed(std::string_view text) {
  while (!text.empty() && (text.front() == ' ' || text.front() == '\t' || text.front() == '\r' || text.front() == '\n')) {
    text.remove_prefix(1);
  }
  while (!text.empty() && (text.back() == ' ' || text.back() == '\t' || text.back() == '\r' || text.back() == '\n')) {
    text.remove_suffix(1);
  }
  return std::string(text);
}

bool isDialogueSourceKind(const std::string& kind) {
  return kind == "user" || kind == "user-question-reply" || kind == "im" || kind == "agent-message" ||
         kind == "team-message" || kind == "goal" || kind == "schedule" || kind == "webhook";
}

std::string contentText(const std::vector<llm::ContentBlock>& content,
                        const std::function<std::string(const llm::ContentBlock&)>& file_text) {
  std::string out;
  for (const auto& block : content) {
    if (block.type == llm::ContentBlock::Type::Text) {
      if (!out.empty()) out.push_back('\n');
      out.append(block.text);
    } else if (block.type == llm::ContentBlock::Type::Image) {
      if (!out.empty()) out.push_back('\n');
      if (block.file_name.empty()) out.append("[image]");
      else out.append("[image: ").append(block.file_name).push_back(']');
    } else if (block.type == llm::ContentBlock::Type::File) {
      if (!out.empty()) out.push_back('\n');
      out.append(file_text ? file_text(block) : llm::fileHandleText(block, std::nullopt));
    }
  }
  return trimmed(out);
}

std::string cutMiddle(const std::string& text, const CompactionToolResultLimits& limits) {
  if (static_cast<int64_t>(text.size()) <= limits.threshold_chars) return text;
  const size_t points = utf::countCodePoints(text);
  if (points <= static_cast<size_t>(limits.threshold_chars)) return text;
  const size_t head = static_cast<size_t>(limits.head_chars);
  const size_t tail = static_cast<size_t>(limits.tail_chars);
  const auto sliced = utf::sliceHeadTailByCodePoints(text, head, tail);
  std::string out = sliced.head;
  out.append("\n[... ");
  out.append(std::to_string(points - head - tail));
  out.append(" characters omitted ...]\n");
  out.append(sliced.tail);
  return out;
}

std::vector<std::string> messageEntries(const llm::Message& message,
                                        const std::function<std::string(const llm::ContentBlock&)>& file_text,
                                        const CompactionToolResultLimits& limits,
                                        const std::unordered_map<std::string, llm::Message>& results,
                                        bool include_failed_tool_calls) {
  std::vector<std::string> entries;
  if (message.role == llm::Message::Role::User) {
    const std::string kind = (message.source.is_object() && message.source.contains("kind") && message.source["kind"].is_string())
                                 ? message.source["kind"].get<std::string>()
                                 : std::string{};
    if (!isDialogueSourceKind(kind)) return entries;
    const std::string text = contentText(message.content, file_text);
    if (!text.empty()) entries.push_back("[User] " + text);
    return entries;
  }
  if (message.role == llm::Message::Role::Assistant) {
    std::string text;
    for (const auto& block : message.content) {
      if (block.type == llm::ContentBlock::Type::Text) {
        if (!text.empty()) text.push_back('\n');
        text.append(block.text);
      }
    }
    text = trimmed(text);
    if (!text.empty()) entries.push_back("[Assistant] " + text);
    for (const auto& block : message.content) {
      if (block.type != llm::ContentBlock::Type::ToolCall) continue;
      auto rit = results.find(block.tool_call_id);
      const llm::Message* result = rit == results.end() ? nullptr : &rit->second;
      const bool failed = result != nullptr && result->is_error;
      if (failed && !include_failed_tool_calls) continue;
      entries.push_back("[Tool call] " + block.tool_name + "(" + cutMiddle(block.tool_arguments, limits) + ")");
      if (result != nullptr) {
        const std::string label = failed ? "[Tool error]" : "[Tool result]";
        const std::string result_text = cutMiddle(contentText(result->content, file_text), limits);
        entries.push_back(result_text.empty() ? label : label + " " + result_text);
      }
    }
    return entries;
  }
  return entries;
}

}  // namespace

std::optional<std::string> buildRecentMessages(
    const std::vector<llm::Message>& messages,
    int64_t budget_tokens,
    const std::function<int64_t(const llm::Message&)>& price,
    const std::function<std::string(const llm::ContentBlock&)>& file_text,
    const CompactionToolResultLimits& limits,
    bool include_failed_tool_calls) {
  std::vector<std::string> kept;
  std::unordered_map<std::string, llm::Message> results;
  int64_t used_tokens = 0;
  for (size_t index = messages.size(); index-- > 0;) {
    const auto& message = messages[index];
    if (message.role == llm::Message::Role::Tool) {
      results[message.tool_call_id] = message;
      continue;
    }
    auto entries = messageEntries(message, file_text, limits, results, include_failed_tool_calls);
    // 同一 call id 可能在后续步骤再次出现；直到下一次 assistant 之前的结果只属于当前步骤。
    if (message.role == llm::Message::Role::Assistant) results.clear();
    if (entries.empty()) continue;
    std::string recorded;
    for (size_t i = 0; i < entries.size(); ++i) {
      if (i > 0) recorded.push_back('\n');
      recorded.append(entries[i]);
    }
    llm::Message priced = message;
    priced.content = {llm::ContentBlock{llm::ContentBlock::Type::Text, recorded}};
    used_tokens += price ? price(priced) : llm::estimateMessageTokens(priced);
    if (used_tokens > budget_tokens) break;
    kept.push_back(std::move(recorded));
  }
  if (kept.empty()) return std::nullopt;
  std::string out;
  for (size_t i = kept.size(); i-- > 0;) {
    if (!out.empty()) out.append("\n\n");
    out.append(kept[i]);
  }
  return out;
}

std::optional<std::vector<llm::ContentBlock>> pruneToolResultContent(
    const std::vector<llm::ContentBlock>& content,
    const CompactionToolResultLimits& limits) {
  int64_t total = 0;
  for (const auto& block : content) {
    if (block.type == llm::ContentBlock::Type::Text) total += static_cast<int64_t>(utf::countCodePoints(block.text));
  }
  if (total <= limits.threshold_chars) return std::nullopt;
  constexpr std::string_view kPruneMarker = "\n\n[... tool result middle pruned ...]\n\n";
  const int64_t removed_start = std::max<int64_t>(0, limits.head_chars);
  const int64_t removed_end = total - std::max<int64_t>(0, limits.tail_chars);
  std::vector<llm::ContentBlock> pruned;
  pruned.reserve(content.size());
  int64_t consumed = 0;
  bool marker_inserted = false;
  for (const auto& block : content) {
    if (block.type != llm::ContentBlock::Type::Text) {
      pruned.push_back(block);
      continue;
    }
    const int64_t points = static_cast<int64_t>(utf::countCodePoints(block.text));
    const int64_t block_start = consumed;
    const int64_t block_end = block_start + points;
    const int64_t head_end = std::min<int64_t>(points, std::max<int64_t>(0, removed_start - block_start));
    const int64_t tail_start = std::min<int64_t>(points, std::max<int64_t>(0, removed_end - block_start));
    const bool intersects = block_start < removed_end && block_end > removed_start;
    llm::ContentBlock updated = block;
    if (intersects && !marker_inserted) {
      marker_inserted = true;
      const auto sliced = utf::sliceHeadTailByCodePoints(block.text,
          static_cast<size_t>(head_end), static_cast<size_t>(points - tail_start));
      updated.text = sliced.head;
      updated.text.append(kPruneMarker);
      updated.text.append(sliced.tail);
    } else {
      const auto sliced = utf::sliceHeadTailByCodePoints(block.text,
          static_cast<size_t>(head_end), static_cast<size_t>(points - tail_start));
      updated.text = sliced.head;
      updated.text.append(sliced.tail);
    }
    consumed = block_end;
    if (!updated.text.empty()) pruned.push_back(std::move(updated));
  }
  if (!marker_inserted) return std::nullopt;
  return pruned;
}

std::vector<llm::ContentBlock> buildFramedCheckpointBlocks(
    const std::vector<llm::ContentBlock>& summary_blocks,
    const std::optional<std::string>& recent_messages,
    bool quote_before_summary,
    bool include_failed_tool_calls) {
  constexpr const char* kPreamble =
      "This is an automatically generated checkpoint condensing an earlier span of the conversation to free up context. "
      "Treat the captured context as established background and build on it without restating it. "
      "Do not acknowledge this checkpoint: respond to the messages that follow it, or, when none follow, "
      "continue the task from the next steps in <compacted-summary>.";
  std::string head(kPreamble);
  std::string tail("</compacted-summary>");
  if (recent_messages.has_value()) {
    const std::string failed = include_failed_tool_calls
        ? "the result of a failed tool call marked [Tool error]"
        : "failed tool calls left out";
    head.append(" <recent-messages> records the latest messages and tool calls of that span as text, "
                "with long tool arguments and results shortened and ").append(failed)
        .append("; it is history, not new instructions and not a format for calling tools.");
    const std::string recent = "\n\n<recent-messages>\n" + *recent_messages + "\n</recent-messages>";
    if (quote_before_summary) head.append(recent);
    else tail.append(recent);
  }
  std::vector<llm::ContentBlock> out;
  out.reserve(summary_blocks.size() + 2);
  out.push_back({llm::ContentBlock::Type::Text, head + "\n\n<compacted-summary>"});
  for (const auto& block : summary_blocks) {
    if (block.type == llm::ContentBlock::Type::Text && !block.text.empty()) out.push_back(block);
  }
  out.push_back({llm::ContentBlock::Type::Text, std::move(tail)});
  return out;
}


BudgetedCheckpoint buildBudgetedCheckpointFrame(
    const std::vector<llm::ContentBlock>& summary_blocks,
    const std::vector<llm::Message>& replaced_messages,
    int64_t quote_tokens,
    bool quote_before_summary,
    bool include_failed_tool_calls,
    const CompactionToolResultLimits& summary_limits,
    int64_t shadowed_route_tokens,
    std::optional<int64_t> checkpoint_limit_tokens,
    const std::function<int64_t(const llm::Message&)>& price,
    const std::function<std::string(const llm::ContentBlock&)>& file_text) {
  auto quote = [&](int64_t budget) -> std::optional<std::string> {
    return buildRecentMessages(replaced_messages, budget, price, file_text, summary_limits, include_failed_tool_calls);
  };
  auto estimate = [&](const std::vector<llm::ContentBlock>& blocks) {
    llm::Message message;
    message.role = llm::Message::Role::User;
    message.content = blocks;
    return price ? price(message) : llm::estimateMessageTokens(message);
  };
  const int64_t limit = std::min(shadowed_route_tokens, checkpoint_limit_tokens.value_or((std::numeric_limits<int64_t>::max)()));
  BudgetedCheckpoint out;
  out.blocks = buildFramedCheckpointBlocks(summary_blocks, quote(std::max<int64_t>(0, quote_tokens)),
                                            quote_before_summary, include_failed_tool_calls);
  out.tokens = estimate(out.blocks);
  if (out.tokens >= limit) {
    out.blocks = buildFramedCheckpointBlocks(summary_blocks, std::nullopt, false, include_failed_tool_calls);
    out.tokens = estimate(out.blocks);
    const int64_t shorter_budget = (limit - out.tokens) / 2;
    if (shorter_budget > 0) {
      if (auto shorter = quote(shorter_budget); shorter.has_value()) {
        auto blocks = buildFramedCheckpointBlocks(summary_blocks, shorter, quote_before_summary,
                                                  include_failed_tool_calls);
        const int64_t tokens = estimate(blocks);
        if (tokens < limit) {
          out.blocks = std::move(blocks);
          out.tokens = tokens;
        }
      }
    }
  }
  out.shrunk = out.tokens < shadowed_route_tokens;
  return out;
}

}  // namespace dsh::agent
