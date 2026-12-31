#include "plugin/builtins/auto_review_compaction.h"

#include <algorithm>
#include <cctype>
#include <unordered_set>

namespace dsh::plugin {

namespace {

std::string trimAscii(std::string_view s) {
  size_t b = 0;
  while (b < s.size() && std::isspace(static_cast<unsigned char>(s[b]))) ++b;
  size_t e = s.size();
  while (e > b && std::isspace(static_cast<unsigned char>(s[e - 1]))) --e;
  return std::string(s.substr(b, e - b));
}

std::string truncateUtf8Safe(std::string_view s, size_t max_bytes) {
  if (s.size() <= max_bytes) return std::string(s);
  size_t cut = max_bytes;
  while (cut > 0 && (static_cast<unsigned char>(s[cut]) & 0xC0u) == 0x80u) --cut;
  return std::string(s.substr(0, cut)) + "...";
}

llm::Message userTextMessage(std::string text) {
  llm::Message m;
  m.role = llm::Message::Role::User;
  m.content.push_back({llm::ContentBlock::Type::Text, std::move(text)});
  return m;
}

// 主压缩块：一个 compaction/summary 及其 shadowedSeqs 区间。
struct MainCompaction {
  std::string compaction_id;
  compat::SessionSeq summary_seq = 0;
  std::vector<compat::SessionSeq> shadowed_seqs;
};

struct CompactionRecord {
  std::string compaction_id;
  std::optional<std::string> prev_compaction_id;
  std::string summary;
};

bool parsePluginRecord(const compat::SessionEvent& ev, CompactionRecord& out) {
  if (ev.type != "plugin:auto-review/compaction" || !ev.data.is_object()) return false;
  const auto& data = ev.data;
  if (!data.contains("compactionId") || !data["compactionId"].is_string()) return false;
  out.compaction_id = data["compactionId"].get<std::string>();
  if (out.compaction_id.empty()) return false;
  if (!data.contains("prevCompactionId")) return false;
  const auto& prev = data["prevCompactionId"];
  if (prev.is_null()) {
    out.prev_compaction_id.reset();
  } else if (prev.is_string() && !prev.get<std::string>().empty()) {
    out.prev_compaction_id = prev.get<std::string>();
  } else {
    return false;
  }
  if (!data.contains("summary") || !data["summary"].is_string()) return false;
  out.summary = data["summary"].get<std::string>();
  if (!data.contains("attempts") ||
      (!data["attempts"].is_number_integer() && !data["attempts"].is_number_unsigned()) ||
      data["attempts"].get<int64_t>() < 0) {
    return false;
  }
  return true;
}

bool seqFromJson(const nlohmann::json& value, compat::SessionSeq& out) {
  if (value.is_number_unsigned()) {
    out = value.get<uint64_t>();
    return true;
  }
  if (value.is_number_integer()) {
    const int64_t seq = value.get<int64_t>();
    if (seq < 0) return false;
    out = static_cast<uint64_t>(seq);
    return true;
  }
  return false;
}

std::vector<MainCompaction> mainCompactions(const std::vector<compat::SessionEvent>& events) {
  std::vector<MainCompaction> blocks;
  for (const auto& ev : events) {
    if (ev.type != "compaction/summary" || !ev.data.is_object()) continue;
    const std::string id = llm::jsonStrOr(ev.data, "compactionId");
    if (id.empty() || !ev.data.contains("shadowedSeqs") || !ev.data["shadowedSeqs"].is_array()) continue;
    MainCompaction block;
    block.compaction_id = id;
    block.summary_seq = ev.seq;
    bool valid = true;
    for (const auto& item : ev.data["shadowedSeqs"]) {
      compat::SessionSeq seq = 0;
      if (!seqFromJson(item, seq)) {
        valid = false;
        break;
      }
      block.shadowed_seqs.push_back(seq);
    }
    if (!valid) continue;
    blocks.push_back(std::move(block));
  }
  std::sort(blocks.begin(), blocks.end(),
            [](const MainCompaction& a, const MainCompaction& b) { return a.summary_seq < b.summary_seq; });
  return blocks;
}

bool samePrev(const CompactionRecord& record, const std::optional<std::string>& prev) {
  if (!prev.has_value()) return !record.prev_compaction_id.has_value();
  return record.prev_compaction_id.has_value() && *record.prev_compaction_id == *prev;
}

}  // namespace

std::string compactionSummaryText(const nlohmann::json& data) {
  if (!data.is_object() || !data.contains("summary")) return {};
  const auto& summary = data["summary"];
  if (summary.is_string()) return summary.get<std::string>();
  if (!summary.is_array()) return {};
  std::string joined;
  for (const auto& block : summary) {
    if (!block.is_object() || !block.contains("text") || !block["text"].is_string()) continue;
    if (block.contains("type") && block["type"].is_string() && block["type"].get<std::string>() != "text") continue;
    if (!joined.empty()) joined.push_back('\n');
    joined.append(block["text"].get<std::string>());
  }
  return joined;
}

std::unordered_map<compat::SessionSeq, std::string> classifyUserMessages(
    const agent::AgentLoop& live, const std::vector<compat::SessionEvent>& events) {
  std::unordered_map<compat::SessionSeq, std::string> roles;
  const auto& header = live.sessionHeader();
  const uint64_t inherited_cnt = live.options().inherited_event_count;
  bool saw_first_own_subagent_prompt = false;
  for (const auto& ev : events) {
    if (ev.type != "user/message" || !ev.data.is_object()) continue;
    const llm::Message msg = llm::messageFromJson(ev.data);
    const std::string src_kind = msg.source.is_object() ? llm::jsonStrOr(msg.source, "kind", "user") : "user";
    std::string role = "fact";
    if (src_kind == "tool") {
      role = "tool";
    } else if (src_kind == "agent-instructions") {
      role = "constraint";
    } else if (src_kind == "compact-checkpoint") {
      role = "checkpoint";
    } else if (src_kind == "agent-message") {
      const std::string sender = llm::jsonStrOr(msg.source, "senderSessionId");
      if (header.parent_session.has_value() && sender == *header.parent_session) {
        role = "direct-parent-instruction";
      }
    } else if (src_kind == "user" || src_kind == "steering") {
      const bool is_own = ev.seq >= inherited_cnt;
      if (header.origin.value_or("") == "subagent" && header.parent_session.has_value() && is_own &&
          !saw_first_own_subagent_prompt) {
        saw_first_own_subagent_prompt = true;
        role = "direct-parent-instruction";
      } else if (is_own || header.origin.value_or("") != "subagent") {
        role = "user-instruction";
      }
    }
    roles[ev.seq] = std::move(role);
  }
  return roles;
}

std::vector<ReviewItem> renderReviewItems(const std::vector<compat::SessionEvent>& events,
                                          const std::unordered_map<compat::SessionSeq, std::string>& roles,
                                          const std::unordered_set<std::string>& pending_ids,
                                          bool include_assistant_text) {
  std::vector<ReviewItem> items;
  for (const auto& ev : events) {
    if (ev.type == "compaction/summary" && ev.data.is_object()) {
      const std::string summary = compactionSummaryText(ev.data);
      if (!summary.empty()) {
        items.push_back({{{"kind", "user-message"},
                          {"role", "checkpoint"},
                          {"text", truncateUtf8Safe(summary, 4000)}},
                         false,
                         false});
      }
      continue;
    }
    if (ev.type == "user/message" && ev.data.is_object()) {
      const llm::Message msg = llm::messageFromJson(ev.data);
      const std::string src_kind = msg.source.is_object() ? llm::jsonStrOr(msg.source, "kind", "user") : "user";
      if (src_kind == "tool") continue;
      const auto found = roles.find(ev.seq);
      const std::string role = found != roles.end() ? found->second : "fact";
      std::string combined_text;
      for (const auto& blk : msg.content) {
        if (blk.type == llm::ContentBlock::Type::Text && !blk.text.empty()) {
          if (!combined_text.empty()) combined_text += "\n";
          combined_text += blk.text;
        }
      }
      combined_text = trimAscii(combined_text);
      if (combined_text.empty()) continue;
      const bool trusted = role == "user-instruction" || role == "direct-parent-instruction";
      items.push_back({{{"kind", "user-message"},
                        {"role", role},
                        {"source", msg.source.is_object() ? msg.source : nlohmann::json{{"kind", src_kind}}},
                        {"text", truncateUtf8Safe(combined_text, 6000)}},
                       false,
                       trusted});
      continue;
    }
    if (ev.type == "tool/call" && ev.data.is_object()) {
      const std::string cid = llm::jsonStrOr(ev.data, "callId");
      if (!cid.empty() && pending_ids.contains(cid)) continue;
      const std::string tname = llm::jsonStrOr(ev.data, "name");
      const std::string targs = llm::jsonStrOr(ev.data, "arguments", "{}");
      if (!tname.empty()) {
        items.push_back({{{"kind", "tool-call"},
                          {"role", "fact"},
                          {"mode", "native"},
                          {"name", tname},
                          {"arguments", truncateUtf8Safe(targs, 1500)}},
                         true,
                         false});
      }
      continue;
    }
    if (include_assistant_text && ev.type == "assistant/message" && ev.data.is_object()) {
      const auto msg_it = ev.data.find("message");
      if (msg_it == ev.data.end() || !msg_it->is_object()) continue;
      const llm::Message msg = llm::messageFromJson(*msg_it);
      std::string combined_text;
      for (const auto& blk : msg.content) {
        if (blk.type == llm::ContentBlock::Type::Text && !blk.text.empty()) {
          if (!combined_text.empty()) combined_text += "\n";
          combined_text += blk.text;
        }
      }
      combined_text = trimAscii(combined_text);
      if (!combined_text.empty()) {
        items.push_back({{{"kind", "assistant-message"},
                          {"role", "fact"},
                          {"text", truncateUtf8Safe(combined_text, 6000)}},
                         false,
                         false});
      }
      for (const auto& blk : msg.content) {
        if (blk.type != llm::ContentBlock::Type::ToolCall || blk.tool_name.empty()) continue;
        items.push_back({{{"kind", "tool-call"},
                          {"role", "fact"},
                          {"mode", "native"},
                          {"name", blk.tool_name},
                          {"arguments", truncateUtf8Safe(blk.tool_arguments, 1500)}},
                         true,
                         false});
      }
    }
  }
  return items;
}

CompactionCatchUpResult runCompactionCatchUp(agent::AgentLoop& live, const ReviewRoute& route,
                                             JudgingRules rules, std::string_view policy,
                                             int64_t context_window, std::stop_token stop) {
  CompactionCatchUpResult out;
  auto snapshot = live.tryEventsSnapshot();
  if (!snapshot) {
    out.status = CatchUpStatus::Failed;
    out.error = snapshot.error();
    return out;
  }
  const auto& events = snapshot.value();
  const auto blocks = mainCompactions(events);
  std::vector<CompactionRecord> records;
  for (const auto& ev : events) {
    CompactionRecord record;
    if (parsePluginRecord(ev, record)) records.push_back(std::move(record));
  }
  out.review_min_seq = blocks.empty() ? 0 : blocks.back().summary_seq;
  std::string summary;
  std::optional<std::string> prev_id;
  std::vector<MainCompaction> pending;
  bool chain_broken = false;
  for (const auto& block : blocks) {
    const CompactionRecord* match = nullptr;
    if (!chain_broken) {
      for (const auto& record : records) {
        if (record.compaction_id == block.compaction_id && samePrev(record, prev_id)) match = &record;
      }
    }
    if (!chain_broken && match != nullptr) {
      summary = match->summary;
      prev_id = block.compaction_id;
      continue;
    }
    chain_broken = true;
    pending.push_back(block);
  }
  out.roles = classifyUserMessages(live, events);
  if (pending.empty()) {
    out.status = CatchUpStatus::Ok;
    out.summary = std::move(summary);
    return out;
  }
  auto cancelled = [&]() {
    out.status = CatchUpStatus::Cancelled;
    out.error = Error::make(ErrorDomain::Cancelled, "CANCELLED", "the review request was cancelled");
    return out;
  };
  for (const auto& block : pending) {
    if (stop.stop_requested()) return cancelled();
    bool has_trusted = false;
    for (const compat::SessionSeq seq : block.shadowed_seqs) {
      const auto found = out.roles.find(seq);
      if (found != out.roles.end() &&
          (found->second == "user-instruction" || found->second == "direct-parent-instruction")) {
        has_trusted = true;
        break;
      }
    }
    const auto append_record = [&](std::string record_summary, int attempts) -> Result<void> {
      nlohmann::json data = {{"compactionId", block.compaction_id},
                             {"prevCompactionId", prev_id.has_value() ? nlohmann::json(*prev_id) : nlohmann::json(nullptr)},
                             {"summary", std::move(record_summary)},
                             {"attempts", attempts}};
      return live.appendPluginEvent("auto-review", "compaction", std::move(data));
    };
    if (!has_trusted) {
      if (stop.stop_requested()) return cancelled();
      auto appended = append_record(summary, 0);
      if (!appended) {
        out.status = CatchUpStatus::Failed;
        out.error = appended.error();
        return out;
      }
      prev_id = block.compaction_id;
      continue;
    }
    std::vector<llm::Message> messages;
    if (!summary.empty()) {
      const nlohmann::json prefix = {
          {"type", "user-instructions-summary"}, {"auth", "trusted"}, {"summary", summary}};
      messages.push_back(userTextMessage(prefix.dump(2)));
    }
    std::unordered_set<compat::SessionSeq> shadowed(block.shadowed_seqs.begin(), block.shadowed_seqs.end());
    std::vector<compat::SessionEvent> span_events;
    for (const auto& ev : events) {
      if (shadowed.contains(ev.seq)) span_events.push_back(ev);
    }
    static const std::unordered_set<std::string> kNoPendingCalls;
    for (const auto& item : renderReviewItems(span_events, out.roles, kNoPendingCalls, true)) {
      messages.push_back(userTextMessage(item.payload.dump(2)));
    }
    messages.push_back(userTextMessage("<dsh-auto type=\"compaction instruction\" auth=\"context\">\n" +
                                       std::string(compactionInstruction()) + "\n</dsh-auto>\n"));
    std::string compacted_summary;
    ExchangeCallbacks callbacks;
    callbacks.parse = [&](const ExchangeAnswer& answer) -> Result<void> {
      auto parsed = parseCompactionSummary(answer.tool_calls, answer.text);
      if (!parsed) return parsed.error();
      compacted_summary = parsed.value();
      return Result<void>::success();
    };
    callbacks.correction = [&](const ExchangeAnswer& answer, const Error& error) {
      return compactionCorrection(answer.message, answer.tool_calls, error.message);
    };
    auto exchange = runReviewExchange(route, rules, policy, context_window, std::move(messages), true,
                                      "the review model did not give a valid compaction summary: ", stop, callbacks);
    if (exchange.status == ExchangeResult::Status::Cancelled) {
      out.status = CatchUpStatus::Cancelled;
      out.error = exchange.error;
      return out;
    }
    if (exchange.status != ExchangeResult::Status::Ok) {
      out.status = CatchUpStatus::Failed;
      out.error = exchange.error;
      return out;
    }
    if (stop.stop_requested()) return cancelled();
    auto appended = append_record(compacted_summary, exchange.attempts);
    if (!appended) {
      out.status = CatchUpStatus::Failed;
      out.error = appended.error();
      return out;
    }
    summary = compacted_summary;
    prev_id = block.compaction_id;
  }
  out.status = CatchUpStatus::Ok;
  out.summary = std::move(summary);
  return out;
}

}  // namespace dsh::plugin
