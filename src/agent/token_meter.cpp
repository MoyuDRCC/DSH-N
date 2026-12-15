#include "agent/token_meter.h"

#include "agent/surface.h"

#include <algorithm>
#include <unordered_map>

namespace dsh::agent {

namespace {

struct AnchorRecord {
  compat::SessionSeq seq = 0;
  int64_t total_usage = 0;
  int64_t header_tool_tokens = 0;
  int64_t anchor_surface_tokens = 0;
};

std::optional<int64_t> extractEventTotalUsage(const nlohmann::json& data) noexcept {
  if (!data.is_object()) return std::nullopt;
  const nlohmann::json* u = nullptr;
  if (data.contains("usage") && data["usage"].is_object()) {
    u = &data["usage"];
  } else if (data.contains("stream") && data["stream"].is_array()) {
    const auto& arr = data["stream"];
    for (auto it = arr.rbegin(); it != arr.rend(); ++it) {
      if (it->is_object() && it->value("type", std::string{}) == "chunk" &&
          it->contains("chunk") && (*it)["chunk"].is_object() &&
          (*it)["chunk"].value("type", std::string{}) == "usage" &&
          (*it)["chunk"].contains("usage") && (*it)["chunk"]["usage"].is_object()) {
        u = &(*it)["chunk"]["usage"];
        break;
      }
    }
  }
  if (!u) return std::nullopt;
  const int64_t total = u->value("inputTokens", int64_t{0}) +
                        u->value("cacheReadTokens", int64_t{0}) +
                        u->value("cacheWriteTokens", int64_t{0}) +
                        u->value("outputTokens", int64_t{0});
  return total > 0 ? std::optional<int64_t>(total) : std::nullopt;
}

}  // namespace

int64_t estimateToolSchemaTokens(const llm::ToolSchema& schema) noexcept {
  int64_t schema_bytes_tokens = 12;
  try {
    schema_bytes_tokens += llm::estimateTokens(schema.input_schema.dump());
  } catch (...) {
  }
  return llm::estimateTokens(schema.name) + llm::estimateTokens(schema.description) + schema_bytes_tokens;
}

int64_t estimateToolListTokens(const std::vector<llm::ToolSchema>& tools) noexcept {
  int64_t total = 0;
  for (const auto& t : tools) {
    total += estimateToolSchemaTokens(t);
  }
  return total;
}

TokenMeasurement measureConversationTokens(const std::vector<compat::SessionEvent>& events,
                                           const std::vector<llm::ToolSchema>& active_tools,
                                           bool model_supports_images) {
  TokenMeasurement out;
  out.tool_tokens = estimateToolListTokens(active_tools);

  auto surface_nodes = buildSurfaceNodes(events);
  out.nodes.reserve(surface_nodes.size());

  std::unordered_map<compat::SessionSeq, size_t> pos_by_seq;
  pos_by_seq.reserve(surface_nodes.size());
  int64_t raw_surface_sum = 0;
  for (size_t i = 0; i < surface_nodes.size(); ++i) {
    const int64_t t = llm::estimateMessageTokens(surface_nodes[i].message, model_supports_images);
    pos_by_seq[surface_nodes[i].seq] = i;
    out.nodes.push_back(PricedSurfaceNode{surface_nodes[i].seq, t});
    raw_surface_sum += t;
  }

  // 对齐原版 @deepseek-ai/dsh-token-meter：先定位仍在活跃 Surface 上且带有真实 usage 的最后一条 assistant/message，
  // 再用单次 O(N) 重放求取锚点时刻的 Surface 估算总和，从而精确捕获锚点前剪枝/替换带来的负向差值
  std::optional<compat::SessionSeq> anchor_seq;
  int64_t anchor_usage_tot = 0;
  for (auto it = events.rbegin(); it != events.rend(); ++it) {
    if (it->type == "assistant/message" && pos_by_seq.contains(it->seq)) {
      if (auto usage_tot = extractEventTotalUsage(it->data)) {
        anchor_seq = it->seq;
        anchor_usage_tot = *usage_tot;
        break;
      }
    }
  }

  std::optional<AnchorRecord> anchor;
  if (anchor_seq.has_value()) {
    // 锚点重放也先应用替换边界，避免每一步重新解压早已退出上下文的工具原文。
    surface_nodes.clear();
    int64_t latest_header_tool_tokens = 0;
    for (const auto& ev : events) {
      if (ev.type == "request/header" && ev.data.is_object() &&
          ev.data.contains("header") && ev.data["header"].is_object()) {
        const auto& hdr = ev.data["header"];
        if (hdr.contains("tools") && hdr["tools"].is_array()) {
          latest_header_tool_tokens = llm::estimateTokens(hdr["tools"].dump());
        } else {
          latest_header_tool_tokens = 0;
        }
      }
      if (ev.seq == *anchor_seq) {
        const int64_t cached_snap =
            model_supports_images ? ev.cached_anchor_tokens_vision : ev.cached_anchor_tokens_text;
        int64_t snap_sum = 0;
        if (cached_snap >= 0) {
          snap_sum = cached_snap;
        } else {
          const auto count = static_cast<size_t>(&ev - events.data()) + 1;
          for (const auto& n : buildSurfacePrefix(std::span(events).first(count))) {
            snap_sum += llm::estimateMessageTokens(n.message, model_supports_images);
          }
        }
        anchor = AnchorRecord{*anchor_seq, anchor_usage_tot, latest_header_tool_tokens, snap_sum};
        break;
      }
    }
  }

  if (anchor.has_value()) {
    const int64_t surface_delta = raw_surface_sum - anchor->anchor_surface_tokens;
    const int64_t tool_delta = (active_tools.empty() && anchor->header_tool_tokens > 0)
                                   ? 0
                                   : (out.tool_tokens - anchor->header_tool_tokens);
    out.anchored_by_usage = true;
    out.anchor_tokens = anchor->total_usage;
    out.delta_tokens = surface_delta + tool_delta;
    out.total_tokens = std::max<int64_t>(0, out.anchor_tokens + out.delta_tokens);
  } else {
    out.total_tokens = raw_surface_sum + out.tool_tokens;
  }
  return out;
}

int64_t computeAutoCompactTrigger(int64_t context_window,
                                  int max_output_tokens,
                                  int64_t configured_override,
                                  int64_t headroom_tokens) noexcept {
  if (context_window <= 0) {
    return configured_override > 0 ? configured_override : 96'000;
  }
  const int64_t effective_out = std::max<int64_t>(0, max_output_tokens);
  const int64_t msg_budget = std::max<int64_t>(4096, context_window - effective_out);
  const int64_t ratio_cap = (context_window * 80) / 100;
  // 对齐原版 compaction-basic/config.ts：优先扣减 headroomTokens（默认 65536），小窗口不足时退化为可用预算 80%
  const int64_t dynamic_trigger =
      (headroom_tokens > 0 && msg_budget > headroom_tokens)
          ? std::min<int64_t>(ratio_cap, msg_budget - headroom_tokens)
          : (msg_budget * 80) / 100;
  if (configured_override > 0 && configured_override < dynamic_trigger) {
    return configured_override;
  }
  return dynamic_trigger;
}

}  // namespace dsh::agent
