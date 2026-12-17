#include "agent/surface.h"

#include "base/log.h"
#include "base/utf.h"
#include "compat/session_store.h"

#include <algorithm>
#include <unordered_set>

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

llm::Message extractEventMessage(const compat::SessionEvent& ev,
                                 size_t max_tool_output_bytes,
                                 bool* out_unpack_failed) {
  if (out_unpack_failed) *out_unpack_failed = false;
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
    if (ev.type == "tool/result" && !ev.packed_tool_content.empty()) {
      // 还原仅内存压缩的大块 tool/result 正文（只拷贝轻量的外层 message 元数据）
      nlohmann::json msg_json = ev.data["message"];
      nlohmann::json content = compat::SessionStore::unpackToolResultContent(ev);
      if (content.is_null()) {
        DSH_LOG_ERROR("surface", "Failed to unpack tool/result content for model surface at seq=" + std::to_string(ev.seq));
        if (out_unpack_failed) *out_unpack_failed = true;
      } else {
        msg_json["content"] = std::move(content);
      }
      m = ensureRole(llm::messageFromJson(msg_json));
    } else {
      m = ensureRole(llm::messageFromJson(ev.data["message"]));
    }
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
  if (const auto* keep = std::get_if<bool>(&ev.surface_op); keep && !*keep) return;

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

namespace {

std::vector<SurfaceNode> buildSurfacePrefixImpl(std::span<const compat::SessionEvent> events,
                                                std::optional<compat::SessionSeq>* out_unpack_failed_seq) {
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
    if (const auto* keep = std::get_if<bool>(&ev.surface_op); keep && !*keep) continue;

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
    bool unpack_failed = false;
    n.message = extractEventMessage(*s.ev, 0, out_unpack_failed_seq ? &unpack_failed : nullptr);
    if (unpack_failed && out_unpack_failed_seq) {
      *out_unpack_failed_seq = s.seq;
      return {};
    }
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

std::vector<llm::Message> nodesToDerivedMessages(std::vector<SurfaceNode> nodes) {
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

}  // namespace

std::vector<SurfaceNode> buildSurfaceNodes(const std::vector<compat::SessionEvent>& events) {
  return buildSurfacePrefix(events);
}

std::vector<SurfaceNode> buildSurfacePrefix(std::span<const compat::SessionEvent> events) {
  return buildSurfacePrefixImpl(events, nullptr);
}

std::vector<llm::Message> deriveMessages(const std::vector<compat::SessionEvent>& events) {
  return nodesToDerivedMessages(buildSurfaceNodes(events));
}

Result<std::vector<llm::Message>> tryDeriveMessages(const std::vector<compat::SessionEvent>& events) {
  std::optional<compat::SessionSeq> failed_seq;
  auto nodes = buildSurfacePrefixImpl(events, &failed_seq);
  if (failed_seq.has_value()) {
    return Error::make(ErrorDomain::Format, "SESSION_TOOL_UNPACK_FAILED",
                       "Failed to unpack tool/result content for model surface at seq=" +
                           std::to_string(*failed_seq));
  }
  return nodesToDerivedMessages(std::move(nodes));
}

namespace {

bool eventHasUsage(const nlohmann::json& data) noexcept {
  if (!data.is_object()) return false;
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
  if (!u) return false;
  return (u->value("inputTokens", int64_t{0}) + u->value("cacheReadTokens", int64_t{0}) +
          u->value("cacheWriteTokens", int64_t{0}) + u->value("outputTokens", int64_t{0})) > 0;
}

const nlohmann::json* findUserSourceObject(const nlohmann::json& data) noexcept {
  if (!data.is_object()) return nullptr;
  if (data.contains("source") && data["source"].is_object()) return &data["source"];
  if (data.contains("message") && data["message"].is_object() &&
      data["message"].contains("source") && data["message"]["source"].is_object()) {
    return &data["message"]["source"];
  }
  return nullptr;
}

// 轻量模拟 Surface 演化，仅收集最终存活的 seq 集合（不解析 JSON 消息体）
std::unordered_set<compat::SessionSeq> collectActiveSurfaceSeqs(
    std::span<const compat::SessionEvent> events,
    bool* out_saw_shadow = nullptr) {
  struct SlotRef {
    compat::SessionSeq seq = 0;
    std::string_view type;
  };
  std::vector<SlotRef> slots;
  slots.reserve(std::min<size_t>(events.size(), 256));
  bool shadowed = false;

  for (const auto& ev : events) {
    if (!compat::isSurfaceEventType(ev.type)) continue;
    if (const auto* keep = std::get_if<bool>(&ev.surface_op); keep && !*keep) continue;
    if (const auto* rep = std::get_if<compat::SurfaceReplace>(&ev.surface_op)) {
      auto first = std::find_if(slots.begin(), slots.end(),
                                [&](const SlotRef& s) { return s.seq == rep->start_seq; });
      auto last = (first == slots.end())
                      ? slots.end()
                      : std::find_if(first, slots.end(),
                                     [&](const SlotRef& s) { return s.seq == rep->end_seq; });
      if (first != slots.end() && last != slots.end()) {
        if (first == slots.begin() && slots[0].type == "system/message" &&
            !(ev.type == "system/message" && first == last)) {
          ++first;
        }
        if (first <= last && first != slots.end()) {
          auto it = slots.erase(first, std::next(last));
          slots.insert(it, SlotRef{ev.seq, ev.type});
          shadowed = true;
        }
      }
    } else {
      slots.push_back(SlotRef{ev.seq, ev.type});
    }
  }
  if (out_saw_shadow) *out_saw_shadow = shadowed;
  std::unordered_set<compat::SessionSeq> seqs;
  seqs.reserve(slots.size() * 2 + 1);
  for (const auto& s : slots) seqs.insert(s.seq);
  return seqs;
}

// 为被遮蔽但携带跨轮重放元数据（loadedTools / skill / goal / 后台子代理 / 目录 / 时间节流）的事件构造极轻量载荷
nlohmann::json extractShadowReplayMetadata(const compat::SessionEvent& ev,
                                           bool keep_todo_meta,
                                           bool keep_skill_catalog,
                                           bool keep_time_context,
                                           bool keep_first_human_preview,
                                           bool preserve_inbox_ids) {
  if (!ev.data.is_object()) return {};
  if (ev.type == "tool/result" || ev.type == "tool/ptc-dispatch") {
    nlohmann::json slim = nlohmann::json::object();
    nlohmann::json meta_out = nlohmann::json::object();
    bool needed = false;
    if (ev.data.contains("meta") && ev.data["meta"].is_object()) {
      const auto& meta = ev.data["meta"];
      if (meta.contains("loadedTools") && meta["loadedTools"].is_array() && !meta["loadedTools"].empty()) {
        meta_out["loadedTools"] = meta["loadedTools"];
        if (meta.contains("cardType")) meta_out["cardType"] = meta["cardType"];
        needed = true;
      }
      if (meta.value("background", false) && meta.contains("childSessionId") && meta["childSessionId"].is_string()) {
        meta_out["background"] = true;
        meta_out["childSessionId"] = meta["childSessionId"];
        needed = true;
      }
      if (keep_todo_meta && ev.data.value("name", std::string{}) == "todo_write" &&
          !ev.data.value("isError", false) && meta.contains("todos") && meta["todos"].is_array()) {
        slim["name"] = "todo_write";
        meta_out["todos"] = meta["todos"];
        needed = true;
      }
    }
    if (!needed) return {};
    slim["meta"] = std::move(meta_out);
    if (ev.data.contains("isError")) slim["isError"] = ev.data["isError"];
    if (ev.data.contains("error")) slim["error"] = ev.data["error"];
    if (ev.data.contains("message") && ev.data["message"].is_object()) {
      const auto& msg = ev.data["message"];
      if (msg.value("isError", false) || msg.value("is_error", false)) {
        slim["message"] = nlohmann::json{{"isError", true}};
      }
    }
    return slim;
  }
  if (ev.type == "session/request" && ev.data.contains("tools") && ev.data["tools"].is_array()) {
    for (const auto& t : ev.data["tools"]) {
      if (!t.is_object()) continue;
      const std::string tname = t.value("name", std::string{});
      if (tname == "document_render" || tname == "document_convert" || tname == "document_recalculate" ||
          tname == "office_render" || tname == "office_convert" || tname == "office_recalculate") {
        return nlohmann::json{{"tools", nlohmann::json::array({{{"name", tname}}})}};
      }
    }
    return {};
  }
  if (ev.type == "user/message") {
    std::string inbox_id;
    if (preserve_inbox_ids) {
      if (ev.data.contains("id") && ev.data["id"].is_string()) {
        inbox_id = ev.data["id"].get<std::string>();
      } else if (ev.data.contains("message") && ev.data["message"].is_object() &&
                 ev.data["message"].contains("id") && ev.data["message"]["id"].is_string()) {
        inbox_id = ev.data["message"]["id"].get<std::string>();
      }
    }
    auto attachInboxId = [&](nlohmann::json out) {
      if (!inbox_id.empty()) out["id"] = std::move(inbox_id);
      return out;
    };
    const nlohmann::json* src = findUserSourceObject(ev.data);
    if (src) {
      const std::string kind = src->value("kind", std::string{});
      if (kind == "skill" || kind == "skill-invocation" ||
          kind == "subagent-settled" || kind == "subagent-notification" ||
          kind == "todo-reminder" || kind == "goal") {
        return attachInboxId(nlohmann::json{{"source", *src}});
      }
      if (keep_skill_catalog && kind == "skill-catalog") {
        nlohmann::json cat_src = {{"kind", "skill-catalog"}, {"entries", nlohmann::json::array()}};
        if (src->contains("entries") && (*src)["entries"].is_array()) {
          cat_src["entries"] = (*src)["entries"];
        }
        return attachInboxId(nlohmann::json{{"source", std::move(cat_src)}});
      }
      if (keep_time_context && kind == "time-context") {
        return attachInboxId(nlohmann::json{{"source", {{"kind", "time-context"}}}});
      }
      if (kind == "user") {
        nlohmann::json out = {{"source", {{"kind", "user"}}}};
        if (keep_first_human_preview) {
          const std::string preview = utf::truncateUtf8Safe(firstTextOf(extractEventMessage(ev)), 256, "");
          if (!preview.empty()) {
            out["content"] = nlohmann::json::array({{{"type", "text"}, {"text", preview}}});
          }
        }
        return attachInboxId(std::move(out));
      }
    }
    // 冷重载流式预裁剪阶段保留被遮蔽 user/message 的 id，供 AgentInbox::hydrateFromEvents 精确去重
    if (!inbox_id.empty()) return nlohmann::json{{"id", std::move(inbox_id)}};
  }
  return {};
}

bool isLightweightControlEvent(std::string_view type) noexcept {
  return type == "session/title" || type == "session/end-seed" ||
         type == "agent-preset/selected" || type == "model/selection" ||
         type == "permission/preset" ||
         type == "sandbox/mode" || type == "approval/policy" ||
         type == "plan/mode" || type == "goal/update" || type == "goal/change" ||
         type == "plugin:dsh-native/goal-criteria" ||
         type == "subagent/spawn" || type == "subagent/end" ||
         type == "subagent/catalog" ||
         type == "session-log-deepseek/delivery-accepted" ||
         type == "todo/write" || type == "todo/update" ||
         type.starts_with("team/") || type.starts_with("feedback/") ||
         type.starts_with("plugin:timeline");
}

// 就地瘦身单条事件；仅在内容或结构真正发生变化时返回 true，保证重复裁剪幂等
bool slimEventInPlace(compat::SessionEvent& ev,
                      nlohmann::json next_data,
                      bool force_non_surface) {
  bool mutated = false;
  if (ev.data != next_data) {
    ev.data = std::move(next_data);
    mutated = true;
  }
  if (force_non_surface) {
    const auto* b = std::get_if<bool>(&ev.surface_op);
    if (!b || *b) {
      ev.surface_op = false;
      mutated = true;
    }
  }
  if (ev.extra_fields.has_value()) {
    ev.extra_fields.reset();
    mutated = true;
  }
  if (!ev.source_event_seqs.empty()) {
    ev.source_event_seqs.clear();
    ev.source_event_seqs.shrink_to_fit();
    mutated = true;
  }
  if (!ev.packed_tool_content.empty()) {
    ev.packed_tool_content.clear();
    ev.packed_tool_content.shrink_to_fit();
    mutated = true;
  }
  if (ev.raw_data_bytes != 0) {
    ev.raw_data_bytes = 0;
    mutated = true;
  }
  return mutated;
}

}  // namespace

bool pruneShadowedHistoryEvents(std::vector<compat::SessionEvent>& events,
                                compat::SessionSeq* out_pruned_below_seq,
                                bool preserve_inbox_events) {
  if (events.size() < 64) return false;

  bool saw_shadow = false;
  std::unordered_set<compat::SessionSeq> keep_full = collectActiveSurfaceSeqs(events, &saw_shadow);
  if (!saw_shadow) return false;

  // 1) 为 token_meter 定位锚点（最新带 usage 的活跃 assistant/message）；
  // 若锚点之后的 SurfaceReplace 遮蔽了锚点时刻的部分历史节点，直接将锚点时刻估算 token 缓存在锚点事件上，
  // 既 100% 保持 token_meter 增量语义精确，又避免为旧锚点保活数百 MiB 已被替换的工具结果
  std::optional<size_t> anchor_idx;
  for (size_t i = events.size(); i > 0; --i) {
    const auto& ev = events[i - 1];
    if (ev.type == "assistant/message" && keep_full.contains(ev.seq) && eventHasUsage(ev.data)) {
      anchor_idx = i - 1;
      break;
    }
  }
  if (anchor_idx.has_value()) {
    auto& anchor_ev = events[*anchor_idx];
    if (anchor_ev.cached_anchor_tokens_text < 0 || anchor_ev.cached_anchor_tokens_vision < 0) {
      auto anchor_seqs = collectActiveSurfaceSeqs(std::span<const compat::SessionEvent>(events).first(*anchor_idx + 1));
      bool anchor_has_shadowed = false;
      for (const auto s : anchor_seqs) {
        if (!keep_full.contains(s)) {
          anchor_has_shadowed = true;
          break;
        }
      }
      if (anchor_has_shadowed) {
        // 先收集锚点之前的 image/offload 目标，再单条流式提取并累计估算，避免构造整份 SurfaceNode 向量引发瞬时峰值
        std::unordered_map<compat::SessionSeq, std::unordered_set<int>> offloaded_imgs;
        for (size_t i = 0; i <= *anchor_idx; ++i) {
          const auto& ev = events[i];
          if (ev.type != "image/offload" || !ev.data.is_object() ||
              !ev.data.contains("targets") || !ev.data["targets"].is_array()) {
            continue;
          }
          for (const auto& tgt : ev.data["targets"]) {
            if (!tgt.is_object() || !tgt.contains("seq") ||
                (!tgt["seq"].is_number_unsigned() && !tgt["seq"].is_number_integer()) ||
                !tgt.contains("imageIndexes") || !tgt["imageIndexes"].is_array()) {
              continue;
            }
            const compat::SessionSeq tseq = tgt["seq"].get<compat::SessionSeq>();
            if (!anchor_seqs.contains(tseq)) continue;
            auto& idx_set = offloaded_imgs[tseq];
            for (const auto& sel : tgt["imageIndexes"]) {
              if (sel.is_number_integer()) idx_set.insert(sel.get<int>());
            }
          }
        }
        int64_t snap_text = 0;
        int64_t snap_vision = 0;
        for (size_t i = 0; i <= *anchor_idx; ++i) {
          const auto& ev = events[i];
          if (!anchor_seqs.contains(ev.seq)) continue;
          llm::Message msg = extractEventMessage(ev);
          if ((ev.type == "user/message" || ev.type == "tool/result") && !offloaded_imgs.empty()) {
            if (auto oit = offloaded_imgs.find(ev.seq); oit != offloaded_imgs.end()) {
              int img_idx = 0;
              for (auto& blk : msg.content) {
                if (blk.type != llm::ContentBlock::Type::Image) continue;
                if (oit->second.contains(img_idx)) blk.image_offloaded = true;
                ++img_idx;
              }
            }
          }
          snap_text += llm::estimateMessageTokens(msg, false);
          snap_vision += llm::estimateMessageTokens(msg, true);
        }
        anchor_ev.cached_anchor_tokens_text = snap_text;
        anchor_ev.cached_anchor_tokens_vision = snap_vision;
      }
    }
  }

  // 2) 保留未闭合的尾轮全部事件以及未闭合的 compaction/start 尾部，保证崩溃恢复与实时增量流式投影完整
  size_t open_turn_idx = events.size();
  for (size_t i = events.size(); i > 0; --i) {
    if (events[i - 1].type == "turn/end") break;
    if (events[i - 1].type == "turn/start") {
      open_turn_idx = i - 1;
      break;
    }
  }
  for (size_t i = open_turn_idx; i < events.size(); ++i) {
    keep_full.insert(events[i].seq);
  }
  size_t open_compact_idx = events.size();
  for (size_t i = events.size(); i > 0; --i) {
    if (events[i - 1].type == "compaction/end") break;
    if (events[i - 1].type == "compaction/start") {
      open_compact_idx = i - 1;
      break;
    }
  }
  for (size_t i = open_compact_idx; i < events.size(); ++i) {
    keep_full.insert(events[i].seq);
  }

  // 3) 反向传递闭包：收集存活 SurfaceReplace 定位所需的 start_seq / end_seq 端点空壳，
  // 确保 buildSurfaceNodes 与 buildSurfacePrefix 在裁剪后的顺序与原始日志完全一致
  std::unordered_set<compat::SessionSeq> keep_shell;
  for (size_t i = events.size(); i > 0; --i) {
    const auto& ev = events[i - 1];
    if (!keep_full.contains(ev.seq) && !keep_shell.contains(ev.seq)) continue;
    if (const auto* rep = std::get_if<compat::SurfaceReplace>(&ev.surface_op)) {
      if (!keep_full.contains(rep->start_seq)) keep_shell.insert(rep->start_seq);
      if (!keep_full.contains(rep->end_seq)) keep_shell.insert(rep->end_seq);
    }
  }

  // 4) 定位当前压缩纪元边界与最新控制锚点（供 RequestHeaderTracker / inspectCommittedSystemState / 预设锁定 / 孤儿轮次恢复使用）
  size_t latest_compaction_summary_idx = 0;
  std::optional<compat::SessionSeq> latest_compaction_summary_seq;
  std::optional<compat::SessionSeq> latest_compaction_end_seq;
  std::optional<compat::SessionSeq> latest_request_context_seq;
  std::optional<compat::SessionSeq> latest_turn_start_seq;
  std::optional<compat::SessionSeq> latest_turn_end_seq;
  for (size_t i = 0; i < events.size(); ++i) {
    const auto& ev = events[i];
    if (ev.type == "compaction/summary") {
      latest_compaction_summary_idx = i;
      latest_compaction_summary_seq = ev.seq;
    } else if (ev.type == "compaction/end" && ev.data.is_object() && !ev.data.contains("error")) {
      latest_compaction_end_seq = ev.seq;
    } else if (ev.type == "request/context") {
      latest_request_context_seq = ev.seq;
    } else if (ev.type == "turn/start") {
      latest_turn_start_seq = ev.seq;
    } else if (ev.type == "turn/end") {
      latest_turn_end_seq = ev.seq;
    }
  }
  // 仅在最新轮次已正常闭合时成对保留 turn/start 与 turn/end，避免未闭合残留触发误修复或遗漏预设锁定状态
  const bool keep_paired_turn_end =
      latest_turn_start_seq.has_value() && latest_turn_end_seq.has_value() &&
      *latest_turn_end_seq > *latest_turn_start_seq;

  // 精简当前压缩纪元内的 request/header：
  // 仅保留(1)纪元首条基线、(2)引入新工具名的增量头、(3)锚点前最新头及(4)全局最新头，
  // 既 100% 等价维持 RequestHeaderTracker/projectWireTools 与 token_meter，又消除数百条重复大工具表
  std::unordered_set<compat::SessionSeq> keep_headers;
  const size_t epoch_start = latest_compaction_summary_seq.has_value() ? (latest_compaction_summary_idx + 1) : 0;
  std::unordered_set<std::string> seen_epoch_tools;
  bool found_epoch_baseline = false;
  std::optional<compat::SessionSeq> latest_hdr_seq;
  for (size_t i = epoch_start; i < events.size(); ++i) {
    const auto& ev = events[i];
    if (ev.type != "request/header") continue;
    latest_hdr_seq = ev.seq;
    if (!ev.data.is_object() || !ev.data.contains("header") || !ev.data["header"].is_object() ||
        !ev.data["header"].contains("tools") || !ev.data["header"]["tools"].is_array()) {
      continue;
    }
    bool adds_new_tool = !found_epoch_baseline;
    found_epoch_baseline = true;
    for (const auto& tj : ev.data["header"]["tools"]) {
      if (!tj.is_object()) continue;
      const std::string tname = tj.value("name", std::string{});
      if (!tname.empty() && seen_epoch_tools.insert(tname).second) {
        adds_new_tool = true;
      }
    }
    if (adds_new_tool) keep_headers.insert(ev.seq);
  }
  if (latest_hdr_seq) keep_headers.insert(*latest_hdr_seq);
  // 始终保留全局最新一条 request/header（即使其位于 compaction/summary 之前，RequestHeaderTracker 构造仍需要）
  for (size_t i = events.size(); i > 0; --i) {
    if (events[i - 1].type == "request/header") {
      keep_headers.insert(events[i - 1].seq);
      break;
    }
  }
  const size_t hdr_limit = anchor_idx.has_value() ? (*anchor_idx + 1) : events.size();
  for (size_t i = hdr_limit; i > 0; --i) {
    if (events[i - 1].type == "request/header") {
      keep_headers.insert(events[i - 1].seq);
      break;
    }
  }

  // 定位最新 todo 锚点与旧版 todo_write，并在其后保留非 Surface 的 assistant/message 计数壳（最多 64 条）
  size_t latest_todo_anchor_idx = events.size();
  std::optional<compat::SessionSeq> latest_legacy_todo_seq;
  bool has_unfinished_todo = false;
  for (size_t i = events.size(); i > 0; --i) {
    const auto& ev = events[i - 1];
    if (ev.type == "todo/write" || ev.type == "todo/update") {
      latest_todo_anchor_idx = i - 1;
      if (ev.data.is_object() && ev.data.contains("todos") && ev.data["todos"].is_array()) {
        for (const auto& t : ev.data["todos"]) {
          if (t.is_object() && t.value("status", std::string{"pending"}) != "completed") {
            has_unfinished_todo = true;
            break;
          }
        }
      }
      break;
    }
    if (ev.type == "tool/result" && ev.data.is_object() &&
        ev.data.value("name", std::string{}) == "todo_write" &&
        !ev.data.value("isError", false) && ev.data.contains("meta") &&
        ev.data["meta"].is_object() && ev.data["meta"].contains("todos") &&
        ev.data["meta"]["todos"].is_array()) {
      latest_todo_anchor_idx = i - 1;
      latest_legacy_todo_seq = ev.seq;
      for (const auto& t : ev.data["meta"]["todos"]) {
        if (t.is_object() && t.value("status", std::string{"pending"}) != "completed") {
          has_unfinished_todo = true;
          break;
        }
      }
      break;
    }
    if (ev.type == "user/message") {
      if (const auto* src = findUserSourceObject(ev.data);
          src && src->value("kind", std::string{}) == "todo-reminder") {
        latest_todo_anchor_idx = i - 1;
        has_unfinished_todo = true;
        break;
      }
    }
  }

  // 定位首条真实人类消息、最新 skill-catalog 与最新 time-context
  std::optional<compat::SessionSeq> first_human_seq;
  std::optional<compat::SessionSeq> latest_skill_catalog_seq;
  std::optional<compat::SessionSeq> latest_time_context_seq;
  for (const auto& ev : events) {
    if (ev.type != "user/message") continue;
    const nlohmann::json* src = findUserSourceObject(ev.data);
    if (!src) continue;
    const std::string kind = src->value("kind", std::string{});
    if (!first_human_seq && kind == "user") first_human_seq = ev.seq;
    else if (kind == "skill-catalog") latest_skill_catalog_seq = ev.seq;
    else if (kind == "time-context") latest_time_context_seq = ev.seq;
  }

  std::vector<compat::SessionEvent> pruned;
  pruned.reserve(keep_full.size() + keep_shell.size() + 64);
  bool changed = false;
  compat::SessionSeq max_pruned_seq = 0;
  int todo_assistant_shells = 0;

  for (size_t i = 0; i < events.size(); ++i) {
    auto& ev = events[i];
    if (keep_full.contains(ev.seq)) {
      pruned.push_back(std::move(ev));
      continue;
    }
    if (ev.type == "request/header") {
      if (keep_headers.contains(ev.seq)) {
        pruned.push_back(std::move(ev));
      } else {
        changed = true;
        max_pruned_seq = std::max(max_pruned_seq, ev.seq);
      }
      continue;
    }
    if ((latest_compaction_summary_seq && ev.seq == *latest_compaction_summary_seq) ||
        (latest_compaction_end_seq && ev.seq == *latest_compaction_end_seq) ||
        (latest_request_context_seq && ev.seq == *latest_request_context_seq) ||
        (latest_turn_start_seq && ev.seq == *latest_turn_start_seq) ||
        (keep_paired_turn_end && ev.seq == *latest_turn_end_seq)) {
      pruned.push_back(std::move(ev));
      continue;
    }
    if (ev.type == "image/offload" && ev.data.is_object() &&
        ev.data.contains("targets") && ev.data["targets"].is_array()) {
      bool touches_live = false;
      for (const auto& tgt : ev.data["targets"]) {
        if (tgt.is_object() && tgt.contains("seq") &&
            (tgt["seq"].is_number_unsigned() || tgt["seq"].is_number_integer()) &&
            keep_full.contains(tgt["seq"].get<compat::SessionSeq>())) {
          touches_live = true;
          break;
        }
      }
      if (touches_live) {
        pruned.push_back(std::move(ev));
      } else {
        changed = true;
        max_pruned_seq = std::max(max_pruned_seq, ev.seq);
      }
      continue;
    }

    const bool keep_todo = latest_legacy_todo_seq.has_value() && ev.seq == *latest_legacy_todo_seq;
    const bool keep_cat = latest_skill_catalog_seq.has_value() && ev.seq == *latest_skill_catalog_seq;
    const bool keep_tc = latest_time_context_seq.has_value() && ev.seq == *latest_time_context_seq;
    const bool keep_preview = first_human_seq.has_value() && ev.seq == *first_human_seq;

    if (keep_shell.contains(ev.seq)) {
      // 保留端点空壳以维持 SurfaceReplace 精确区间定位，清空大载荷释放内存
      nlohmann::json slim = extractShadowReplayMetadata(ev, keep_todo, keep_cat, keep_tc, keep_preview, preserve_inbox_events);
      if (slimEventInPlace(ev, slim.is_object() ? std::move(slim) : nlohmann::json::object(), false)) {
        changed = true;
        max_pruned_seq = std::max(max_pruned_seq, ev.seq);
      }
      pruned.push_back(std::move(ev));
      continue;
    }
    if (isLightweightControlEvent(ev.type) ||
        (preserve_inbox_events && ev.type == "agent/inbox/spliced")) {
      pruned.push_back(std::move(ev));
      continue;
    }
    // 未完成 Todo 锚点之后的被遮蔽 assistant/message 保留极轻量计数壳（上限 64 条），维持 64 步提醒周期准确
    if (ev.type == "assistant/message" && has_unfinished_todo &&
        i > latest_todo_anchor_idx && todo_assistant_shells < 64) {
      ++todo_assistant_shells;
      if (slimEventInPlace(ev, nlohmann::json::object(), true)) {
        changed = true;
        max_pruned_seq = std::max(max_pruned_seq, ev.seq);
      }
      pruned.push_back(std::move(ev));
      continue;
    }
    // 已被遮蔽的非端点事件：仅当携带跨轮重放元数据时保留非 Surface 轻量骨架
    nlohmann::json slim = extractShadowReplayMetadata(ev, keep_todo, keep_cat, keep_tc, keep_preview, preserve_inbox_events);
    if (slim.is_object() && !slim.empty()) {
      if (slimEventInPlace(ev, std::move(slim), true)) {
        changed = true;
        max_pruned_seq = std::max(max_pruned_seq, ev.seq);
      }
      pruned.push_back(std::move(ev));
      continue;
    }
    changed = true;
    max_pruned_seq = std::max(max_pruned_seq, ev.seq);
  }

  if (!changed) {
    // 循环内已通过 std::move 将全部保留项移入 pruned，无逻辑裁剪时必须 O(1) 移回以保持原向量完整
    events = std::move(pruned);
    return false;
  }
  pruned.shrink_to_fit();
  events = std::move(pruned);
  if (out_pruned_below_seq) {
    *out_pruned_below_seq = std::max(*out_pruned_below_seq, max_pruned_seq);
  }
  return true;
}

std::string extractSessionTitle(const std::vector<compat::SessionEvent>& events, size_t max_bytes) {
  std::string explicit_title;
  std::string fallback_title;
  std::string first_user;
  for (const auto& ev : events) {
    if (ev.type == "session/title" && ev.data.is_object()) {
      if (ev.data.contains("title") && ev.data["title"].is_string()) {
        const std::string sk = (ev.data.contains("source") && ev.data["source"].is_object())
                                   ? ev.data["source"].value("kind", std::string{})
                                   : std::string{};
        // 兜底标题优先级低于用户/模型显式标题，避免首轮异步标题竞态被迟到的 fallback 覆盖
        if (sk == "fallback") {
          fallback_title = ev.data["title"].get<std::string>();
        } else {
          explicit_title = ev.data["title"].get<std::string>();
        }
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
  if (!fallback_title.empty()) return utf::truncateUtf8Safe(fallback_title, max_bytes);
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
