#include "llm/replay_transform.h"

#include "base/crypto.h"

#include <algorithm>
#include <cctype>
#include <unordered_map>
#include <unordered_set>

namespace dsh::llm {

namespace {

constexpr std::string_view kAnthropicDigestSeed = "dsh-anthropic-prefix-binding";

// 判断历史 assistant 消息是否由当前目标路由（provider + model）产出；未记录来源的测试夹具默认视为同模型
bool isSameModelSource(const Message& msg, const ModelSelection& target) {
  if (!msg.source.is_object()) return true;
  const std::string prov = jsonStrOr(msg.source, "provider");
  const std::string mod = jsonStrOr(msg.source, "model");
  if (prov.empty() && mod.empty()) return true;
  if (!prov.empty() && !target.provider.empty() && prov != target.provider) return false;
  if (!mod.empty() && !target.model.empty() && mod != target.model) return false;
  return true;
}

bool isValidAnthropicToolId(std::string_view id) noexcept {
  if (id.empty() || id.size() > 64) return false;
  for (unsigned char c : id) {
    if (!(std::isalnum(c) || c == '_' || c == '-')) return false;
  }
  return true;
}

// 确定性归一化跨协议 tool_call_id，保留可读前缀并用短哈希防截断碰撞
std::string normalizeToolCallId(std::string_view raw,
                                TargetProtocol proto,
                                std::unordered_map<std::string, std::string>& id_map,
                                std::unordered_set<std::string>& used_ids) {
  if (raw.empty()) return {};
  const std::string key(raw);
  if (auto it = id_map.find(key); it != id_map.end()) return it->second;

  std::string norm;
  if (proto == TargetProtocol::AnthropicMessages || proto == TargetProtocol::DeepSeekMessages) {
    if (isValidAnthropicToolId(raw)) {
      norm = key;
    } else {
      std::string cleaned;
      cleaned.reserve(std::min<size_t>(raw.size(), 48));
      for (unsigned char c : raw) {
        if (cleaned.size() >= 48) break;
        cleaned.push_back((std::isalnum(c) || c == '_' || c == '-') ? static_cast<char>(c) : '_');
      }
      if (cleaned.empty()) cleaned = "tc";
      norm = cleaned + "_" + crypto::sha256Hex(raw).substr(0, 12);
    }
  } else if (proto == TargetProtocol::OpenAiCompletions) {
    if (raw.size() <= 40) {
      norm = key;
    } else {
      norm = std::string(raw.substr(0, 27)) + "_" + crypto::sha256Hex(raw).substr(0, 12);
    }
  } else {
    norm = key;
  }

  // 极端碰撞兜底：追加递增后缀同时保持长度上限
  const size_t max_len = (proto == TargetProtocol::OpenAiCompletions) ? 40 : 64;
  std::string unique = norm;
  int suffix = 1;
  while (unique != key && used_ids.contains(unique)) {
    const std::string tag = "_" + std::to_string(suffix++);
    unique = norm.substr(0, max_len > tag.size() ? (max_len - tag.size()) : 0) + tag;
  }
  used_ids.insert(unique);
  id_map.emplace(key, unique);
  return unique;
}

std::string chainDigest(std::string_view prev, const nlohmann::json& value) {
  std::string buf;
  const std::string dumped = value.dump();
  buf.reserve(prev.size() + 1 + dumped.size());
  buf.append(prev);
  buf.push_back('\0');
  buf.append(dumped);
  return crypto::sha256Hex(buf);
}

// 构造参与前缀绑定的规范化消息指纹（忽略临时展示字段，聚焦模型可见语义）
nlohmann::json canonicalMessageForDigest(const Message& msg) {
  nlohmann::json blocks = nlohmann::json::array();
  for (const auto& b : msg.content) {
    switch (b.type) {
      case ContentBlock::Type::Text:
        blocks.push_back({{"t", "text"}, {"v", b.text}});
        break;
      case ContentBlock::Type::Reasoning:
        blocks.push_back({{"t", "reason"}, {"v", b.text}, {"s", b.signature}});
        break;
      case ContentBlock::Type::ToolCall:
        blocks.push_back({{"t", "call"}, {"id", b.tool_call_id}, {"n", b.tool_name}, {"a", b.tool_arguments}});
        break;
      case ContentBlock::Type::Image:
        blocks.push_back({{"t", "img"}, {"h", b.image_hash}, {"off", b.image_offloaded}});
        break;
      case ContentBlock::Type::File:
        blocks.push_back({{"t", "file"}, {"n", b.file_name}, {"b", b.file_bytes}});
        break;
      case ContentBlock::Type::ToolAddition:
        blocks.push_back({{"t", "tadd"}, {"n", b.tool_name}});
        break;
      case ContentBlock::Type::ToolRemoval:
        blocks.push_back({{"t", "trem"}, {"n", b.tool_name}});
        break;
    }
  }
  return {
      {"r", static_cast<int>(msg.role)},
      {"tc", msg.tool_call_id},
      {"err", msg.is_error},
      {"c", std::move(blocks)},
  };
}

// 查找末尾正处于工具结果续传回合的最后一条 assistant 索引（manual thinking 下须保留其思考块）
int findOpenToolRoundAssistant(const std::vector<Message>& msgs) {
  int tool_results = 0;
  for (int i = static_cast<int>(msgs.size()) - 1; i >= 0; --i) {
    if (msgs[static_cast<size_t>(i)].role == Message::Role::Assistant) {
      return tool_results > 0 ? i : -1;
    }
    if (msgs[static_cast<size_t>(i)].role != Message::Role::Tool) return -1;
    ++tool_results;
  }
  return -1;
}

bool hasSignedThinking(const Message& msg) {
  for (const auto& b : msg.content) {
    if (b.type == ContentBlock::Type::Reasoning && !b.signature.empty()) return true;
  }
  return false;
}

}  // namespace

ReplayTransformResult transformMessagesForTarget(const GenerateRequest& req,
                                                 TargetProtocol proto,
                                                 bool manual_thinking) {
  ReplayTransformResult res;
  res.messages.reserve(req.messages.size() + 4);

  std::unordered_map<std::string, std::string> tool_id_map;
  std::unordered_set<std::string> used_tool_ids;

  // 第一阶段：跨模型思考/签名剥离、中断空回复过滤、tool_call_id 归一化与孤儿调用补全
  std::vector<std::string> pending_call_ids;
  std::unordered_set<std::string> answered_call_ids;
  std::vector<ContentBlock> split_error_images;

  auto flushSplitErrorImages = [&]() {
    if (split_error_images.empty()) return;
    Message img_user;
    img_user.role = Message::Role::User;
    img_user.content.push_back({ContentBlock::Type::Text, "[Image attached to previous error tool result]"});
    for (auto& img : split_error_images) {
      img_user.content.push_back(std::move(img));
    }
    split_error_images.clear();
    res.messages.push_back(std::move(img_user));
  };

  auto flushOrphanToolCalls = [&]() {
    if (pending_call_ids.empty()) return;
    for (const auto& cid : pending_call_ids) {
      if (answered_call_ids.contains(cid)) continue;
      Message synth;
      synth.role = Message::Role::Tool;
      synth.tool_call_id = cid;
      synth.is_error = true;
      synth.content.push_back({ContentBlock::Type::Text, "No result provided"});
      res.messages.push_back(std::move(synth));
    }
    pending_call_ids.clear();
    answered_call_ids.clear();
  };

  for (const auto& orig : req.messages) {
    if (orig.role != Message::Role::Tool) {
      flushOrphanToolCalls();
      flushSplitErrorImages();
    }

    Message m = orig;
    if (m.role == Message::Role::Assistant) {
      const bool same_model = isSameModelSource(m, req.selection);
      const bool interrupted = m.source.is_object() && jsonBoolOr(m.source, "interrupted", false);

      std::vector<ContentBlock> kept;
      kept.reserve(m.content.size());
      bool has_visible_or_call = false;

      for (auto& b : m.content) {
        if (b.type == ContentBlock::Type::Reasoning) {
          if (!same_model) continue;
          kept.push_back(std::move(b));
        } else if (b.type == ContentBlock::Type::ToolCall) {
          if (!same_model) b.signature.clear();
          b.tool_call_id = normalizeToolCallId(b.tool_call_id, proto, tool_id_map, used_tool_ids);
          if (!b.tool_call_id.empty()) pending_call_ids.push_back(b.tool_call_id);
          has_visible_or_call = true;
          kept.push_back(std::move(b));
        } else {
          if (b.type == ContentBlock::Type::Text && !b.text.empty()) has_visible_or_call = true;
          kept.push_back(std::move(b));
        }
      }

      // 跳过仅含思考块的中断半成品，或跨模型剥离思考后变空的助手消息
      if (kept.empty() || (interrupted && !has_visible_or_call)) {
        pending_call_ids.clear();
        answered_call_ids.clear();
        continue;
      }
      m.content = std::move(kept);
      res.messages.push_back(std::move(m));
      continue;
    }

    if (m.role == Message::Role::Tool) {
      m.tool_call_id = normalizeToolCallId(m.tool_call_id, proto, tool_id_map, used_tool_ids);
      if (!m.tool_call_id.empty()) answered_call_ids.insert(m.tool_call_id);

      // 对齐原版 pi-ai：Anthropic 拒绝在 is_error=true 的 tool_result 中直接携带图片，需拆出到紧随其后的 user 消息
      if (proto == TargetProtocol::AnthropicMessages && m.is_error) {
        std::vector<ContentBlock> kept;
        kept.reserve(m.content.size());
        bool has_text = false;
        for (auto& b : m.content) {
          if (b.type == ContentBlock::Type::Image && !b.image_offloaded) {
            split_error_images.push_back(std::move(b));
          } else {
            if (b.type == ContentBlock::Type::Text && !b.text.empty()) has_text = true;
            kept.push_back(std::move(b));
          }
        }
        if (!has_text && !split_error_images.empty()) {
          kept.push_back({ContentBlock::Type::Text, "(error tool result contained image attachment; see next message)"});
        }
        m.content = std::move(kept);
      }
      res.messages.push_back(std::move(m));
      continue;
    }

    res.messages.push_back(std::move(m));
  }

  flushOrphanToolCalls();
  flushSplitErrorImages();

  // 第二阶段：Anthropic Messages 前缀摘要绑定（检测 Compaction / Pruning 导致的前缀变更并剔除失配签名思考块）
  if (proto == TargetProtocol::AnthropicMessages) {
    nlohmann::json tools_canon = nlohmann::json::array();
    for (const auto& t : req.tools) {
      tools_canon.push_back({{"n", t.name}, {"d", t.description}, {"s", t.input_schema}});
    }
    std::string digest = chainDigest(
        kAnthropicDigestSeed, {{"sys", req.system_prompt}, {"tools", std::move(tools_canon)}});
    const int open_tool_idx = manual_thinking ? findOpenToolRoundAssistant(res.messages) : -1;

    for (size_t i = 0; i < res.messages.size(); ++i) {
      auto& msg = res.messages[i];
      if (msg.role == Message::Role::Assistant && static_cast<int>(i) != open_tool_idx &&
          hasSignedThinking(msg) && msg.source.is_object() && !jsonStrOr(msg.source, "provider").empty()) {
        const std::string recorded = jsonStrOr(msg.source, "prefixDigest");
        if (recorded != digest) {
          std::erase_if(msg.content, [](const ContentBlock& b) {
            return b.type == ContentBlock::Type::Reasoning && !b.signature.empty();
          });
        }
      }
      digest = chainDigest(digest, canonicalMessageForDigest(msg));
    }
    res.prefix_digest = std::move(digest);
  }

  return res;
}

}  // namespace dsh::llm
