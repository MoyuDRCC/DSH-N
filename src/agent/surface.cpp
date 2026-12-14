#include "agent/surface.h"

#include "base/utf.h"

#include <algorithm>

namespace dsh::agent {

namespace {

std::string firstTextOf(const llm::Message& msg) {
  for (const auto& b : msg.content) {
    if (b.type == llm::ContentBlock::Type::Text && !b.text.empty()) {
      return b.text;
    }
  }
  return {};
}

}  // namespace

llm::Message extractEventMessage(const compat::SessionEvent& ev, size_t max_tool_output_bytes) {
  auto ensureRole = [&](llm::Message m) {
    if (ev.type == "assistant/message") m.role = llm::Message::Role::Assistant;
    else if (ev.type == "tool/result") m.role = llm::Message::Role::Tool;
    else if (ev.type == "system/message") m.role = llm::Message::Role::System;
    else if (ev.type == "developer/message") m.role = llm::Message::Role::Developer;
    else if (ev.type == "user/message") m.role = llm::Message::Role::User;
    return m;
  };

  llm::Message m;
  if (ev.data.is_object() && ev.data.contains("message") && ev.data["message"].is_object()) {
    m = ensureRole(llm::messageFromJson(ev.data["message"]));
  } else {
    m = ensureRole(llm::messageFromJson(ev.data));
    if (ev.type == "tool/result" && m.content.empty() && ev.data.is_object()) {
      if (ev.data.contains("output") && ev.data["output"].is_string()) {
        m.content.push_back({llm::ContentBlock::Type::Text, ev.data["output"].get<std::string>()});
      } else if (ev.data.contains("result") && ev.data["result"].is_string()) {
        m.content.push_back({llm::ContentBlock::Type::Text, ev.data["result"].get<std::string>()});
      } else if (ev.data.contains("result") && !ev.data["result"].is_null()) {
        std::string dumped = ev.data["result"].dump();
        if (max_tool_output_bytes > 0 && dumped.size() > max_tool_output_bytes) {
          dumped = utf::capUtf8Prefix(dumped, max_tool_output_bytes);
        }
        m.content.push_back({llm::ContentBlock::Type::Text, std::move(dumped)});
      }
    }
  }

  if (max_tool_output_bytes > 0 && m.role == llm::Message::Role::Tool) {
    for (auto& blk : m.content) {
      if (blk.text.size() > max_tool_output_bytes) {
        blk.text = utf::capUtf8Prefix(blk.text, max_tool_output_bytes) + "\n…";
      }
    }
  }
  return m;
}

SurfaceAccumulator::SurfaceAccumulator(size_t initial_reserve) {
  if (initial_reserve > 0) {
    nodes_.reserve(initial_reserve);
  }
}

void SurfaceAccumulator::feed(const compat::SessionEvent& ev, size_t max_tool_output_bytes) {
  // 处理 image/offload 消息投影事件：保持原节点 seq 与 message.id 不变，按深度优先图片索引标记 offloaded
  if (ev.type == "image/offload" && ev.data.is_object() &&
      ev.data.contains("targets") && ev.data["targets"].is_array()) {
    bool mutated = false;
    for (const auto& tgt : ev.data["targets"]) {
      if (!tgt.is_object() || !tgt.contains("seq") ||
          (!tgt["seq"].is_number_unsigned() && !tgt["seq"].is_number_integer()) ||
          !tgt.contains("imageIndexes") || !tgt["imageIndexes"].is_array()) {
        continue;
      }
      const compat::SessionSeq target_seq = tgt["seq"].get<compat::SessionSeq>();
      auto it = std::find_if(nodes_.begin(), nodes_.end(),
                             [&](const SurfaceNode& n) { return n.seq == target_seq; });
      if (it == nodes_.end() ||
          (it->event_type != "user/message" && it->event_type != "tool/result")) {
        continue;
      }
      int img_idx = 0;
      for (auto& blk : it->message.content) {
        if (blk.type != llm::ContentBlock::Type::Image) continue;
        for (const auto& sel : tgt["imageIndexes"]) {
          if (sel.is_number_integer() && sel.get<int>() == img_idx && !blk.image_offloaded) {
            blk.image_offloaded = true;
            mutated = true;
          }
        }
        ++img_idx;
      }
    }
    if (mutated) ++content_generation_;
    return;
  }

  if (!compat::isSurfaceEventType(ev.type)) return;

  SurfaceNode node;
  node.seq = ev.seq;
  node.event_type = ev.type;
  node.message = extractEventMessage(ev, max_tool_output_bytes);

  if (const auto* rep = std::get_if<compat::SurfaceReplace>(&ev.surface_op)) {
    // 按当前活跃 Surface 数组位置精确查找闭区间 [start_seq, end_seq]，支持多轮剪枝/压缩后 start_seq > end_seq
    auto first = std::find_if(nodes_.begin(), nodes_.end(),
                              [&](const SurfaceNode& n) { return n.seq == rep->start_seq; });
    auto last = (first == nodes_.end())
                    ? nodes_.end()
                    : std::find_if(first, nodes_.end(),
                                   [&](const SurfaceNode& n) { return n.seq == rep->end_seq; });
    if (first != nodes_.end() && last != nodes_.end()) {
      // 保护 nodes_[0] 系统头节点：仅允许 system/message 执行长度为 1 的原位刷新
      if (first == nodes_.begin() && nodes_[0].event_type == "system/message" &&
          !(ev.type == "system/message" && first == last)) {
        ++first;
      }
      if (first <= last && first != nodes_.end()) {
        auto it = nodes_.erase(first, std::next(last));
        nodes_.insert(it, std::move(node));
        ++replace_generation_;
        ++content_generation_;
      }
    }
  } else {
    nodes_.push_back(std::move(node));
    ++content_generation_;
  }
}

std::vector<SurfaceNode> buildSurfaceNodes(const std::vector<compat::SessionEvent>& events) {
  // 零冗余延迟物化：先在轻量描述符层完成全部 SurfaceReplace 切片与 image/offload 标记，
  // 仅对最终存活的少量活跃节点解析 JSON 消息体，避免已被 Compaction 遮蔽的数千条历史事件重复分配内存
  struct LazySlot {
    compat::SessionSeq seq = 0;
    const compat::SessionEvent* ev = nullptr;
    uint64_t offload_bits = 0;
    std::vector<int> extra_offloads;
  };
  std::vector<LazySlot> slots;
  slots.reserve(std::min<size_t>(events.size(), 256));

  for (const auto& ev : events) {
    if (ev.type == "image/offload" && ev.data.is_object() &&
        ev.data.contains("targets") && ev.data["targets"].is_array()) {
      for (const auto& tgt : ev.data["targets"]) {
        if (!tgt.is_object() || !tgt.contains("seq") ||
            (!tgt["seq"].is_number_unsigned() && !tgt["seq"].is_number_integer()) ||
            !tgt.contains("imageIndexes") || !tgt["imageIndexes"].is_array()) {
          continue;
        }
        const compat::SessionSeq target_seq = tgt["seq"].get<compat::SessionSeq>();
        auto it = std::find_if(slots.begin(), slots.end(),
                               [&](const LazySlot& s) { return s.seq == target_seq; });
        if (it == slots.end() ||
            (it->ev->type != "user/message" && it->ev->type != "tool/result")) {
          continue;
        }
        for (const auto& sel : tgt["imageIndexes"]) {
          if (!sel.is_number_integer()) continue;
          const int idx = sel.get<int>();
          if (idx >= 0 && idx < 64) it->offload_bits |= (uint64_t{1} << idx);
          else if (idx >= 64) it->extra_offloads.push_back(idx);
        }
      }
      continue;
    }

    if (!compat::isSurfaceEventType(ev.type)) continue;

    LazySlot next{ev.seq, &ev, 0, {}};
    if (const auto* rep = std::get_if<compat::SurfaceReplace>(&ev.surface_op)) {
      auto first = std::find_if(slots.begin(), slots.end(),
                                [&](const LazySlot& s) { return s.seq == rep->start_seq; });
      auto last = (first == slots.end())
                      ? slots.end()
                      : std::find_if(first, slots.end(),
                                     [&](const LazySlot& s) { return s.seq == rep->end_seq; });
      if (first != slots.end() && last != slots.end()) {
        if (first == slots.begin() && slots[0].ev->type == "system/message" &&
            !(ev.type == "system/message" && first == last)) {
          ++first;
        }
        if (first <= last && first != slots.end()) {
          auto it = slots.erase(first, std::next(last));
          slots.insert(it, std::move(next));
        }
      }
    } else {
      slots.push_back(std::move(next));
    }
  }

  std::vector<SurfaceNode> out;
  out.reserve(slots.size());
  for (const auto& s : slots) {
    SurfaceNode n;
    n.seq = s.seq;
    n.event_type = s.ev->type;
    n.message = extractEventMessage(*s.ev);
    if (s.offload_bits != 0 || !s.extra_offloads.empty()) {
      int img_idx = 0;
      for (auto& blk : n.message.content) {
        if (blk.type != llm::ContentBlock::Type::Image) continue;
        const bool hit = (img_idx < 64)
                             ? ((s.offload_bits & (uint64_t{1} << img_idx)) != 0)
                             : (std::find(s.extra_offloads.begin(), s.extra_offloads.end(), img_idx) !=
                                s.extra_offloads.end());
        if (hit) blk.image_offloaded = true;
        ++img_idx;
      }
    }
    out.push_back(std::move(n));
  }
  return out;
}

std::vector<llm::Message> deriveMessages(const std::vector<compat::SessionEvent>& events) {
  auto nodes = buildSurfaceNodes(events);
  std::vector<llm::Message> out;
  out.reserve(nodes.size());
  for (auto& n : nodes) {
    if ((n.event_type == "system/message" ||
         n.event_type == "developer/message" ||
         n.event_type == "assistant/message") &&
        n.message.content.empty()) {
      continue;
    }
    out.push_back(std::move(n.message));
  }
  return out;
}

std::string extractSessionTitle(const std::vector<compat::SessionEvent>& events, size_t max_bytes) {
  std::string explicit_title;
  std::string first_user;
  for (const auto& ev : events) {
    if (ev.type == "session/title" && ev.data.is_object()) {
      if (ev.data.contains("title") && ev.data["title"].is_string()) {
        explicit_title = ev.data["title"].get<std::string>();
      }
    } else if (first_user.empty() && ev.type == "user/message") {
      std::string kind = "user";
      if (ev.data.is_object() && ev.data.contains("source") && ev.data["source"].is_object()) {
        kind = ev.data["source"].value("kind", std::string{"user"});
      }
      const std::string candidate = firstTextOf(extractEventMessage(ev));
      if (kind == "user" && !candidate.starts_with("<system-reminder>") &&
          !candidate.starts_with("Time sampled while preparing turn ")) {
        first_user = candidate;
      }
    }
  }
  if (!explicit_title.empty()) return utf::truncateUtf8Safe(explicit_title, max_bytes);
  if (!first_user.empty()) return utf::truncateUtf8Safe(first_user, max_bytes);
  return "新会话";
}

std::vector<TurnOutlineEntry> buildTurnOutline(const std::vector<compat::SessionEvent>& events) {
  std::vector<TurnOutlineEntry> outline;
  int current_turn = 0;
  for (const auto& ev : events) {
    if (ev.type == "turn/start" && ev.data.is_object()) {
      current_turn = ev.data.contains("turn") && ev.data["turn"].is_number_integer()
                         ? ev.data["turn"].get<int>()
                         : (current_turn + 1);
      outline.push_back(TurnOutlineEntry{current_turn, ev.seq, {}});
    } else if (ev.type == "user/message" && !outline.empty() && outline.back().preview.empty()) {
      outline.back().preview = utf::truncateUtf8Safe(firstTextOf(extractEventMessage(ev)), 48);
    }
  }
  return outline;
}

std::optional<int> findUnclosedTurn(const std::vector<compat::SessionEvent>& events) {
  std::optional<int> open_turn;
  for (const auto& ev : events) {
    if (ev.type == "turn/start" && ev.data.is_object()) {
      open_turn = ev.data.contains("turn") && ev.data["turn"].is_number_integer()
                      ? ev.data["turn"].get<int>()
                      : 1;
    } else if (ev.type == "turn/end") {
      open_turn.reset();
    }
  }
  return open_turn;
}

}  // namespace dsh::agent
