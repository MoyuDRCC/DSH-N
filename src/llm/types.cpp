#include "llm/types.h"

#include "base/crypto.h"
#include "compat/attachments.h"

namespace dsh::llm {

void AssistantStreamAccumulator::push(const StreamChunk& c) {
  constexpr int kMaxBlockIndex = 4096;
  // 限制线协议块索引范围，防止畸形或超大 index 触发内存膨胀或死循环
  auto ensureBlock = [&](int raw_idx, ContentBlock::Type t, const char* block_type_str) -> ContentBlock* {
    if (raw_idx < 0 || raw_idx > kMaxBlockIndex) {
      return nullptr;
    }
    const size_t idx = static_cast<size_t>(raw_idx);
    while (blocks_.size() <= idx) {
      const int new_idx = static_cast<int>(blocks_.size());
      blocks_.push_back(ContentBlock{t, {}, {}, {}, {}, {}, {}, {}});
      if (static_cast<size_t>(new_idx) == idx) {
        CompactRun bs;
        bs.type = "chunk";
        bs.time0 = c.time_ms;
        bs.raw_chunk = {{"type", "block-start"}, {"index", new_idx}, {"blockType", block_type_str}};
        runs_.push_back(std::move(bs));
      }
    }
    return &blocks_[idx];
  };

  switch (c.kind) {
    case StreamChunk::Kind::TextDelta: {
      auto* blk = ensureBlock(c.index, ContentBlock::Type::Text, "text");
      if (blk == nullptr) break;
      blk->type = ContentBlock::Type::Text;
      blk->text.append(c.text);
      if (!runs_.empty() && runs_.back().type == "text-chunks" && runs_.back().index == c.index) {
        runs_.back().dt.push_back(std::max<int64_t>(0, c.time_ms - runs_.back().last_time));
        runs_.back().last_time = std::max(runs_.back().last_time, c.time_ms);
        runs_.back().items.push_back(c.text);
      } else {
        CompactRun r;
        r.type = "text-chunks";
        r.time0 = c.time_ms;
        r.last_time = c.time_ms;
        r.index = c.index;
        // dt 仅记录相邻增量间隔，长度严格等于 texts.length - 1
        r.items.push_back(c.text);
        runs_.push_back(std::move(r));
      }
      break;
    }
    case StreamChunk::Kind::ReasoningDelta: {
      auto* blk = ensureBlock(c.index, ContentBlock::Type::Reasoning, "reasoning");
      if (blk == nullptr) break;
      blk->type = ContentBlock::Type::Reasoning;
      blk->text.append(c.text);
      if (!runs_.empty() && runs_.back().type == "reasoning-chunks" && runs_.back().index == c.index) {
        runs_.back().dt.push_back(std::max<int64_t>(0, c.time_ms - runs_.back().last_time));
        runs_.back().last_time = std::max(runs_.back().last_time, c.time_ms);
        runs_.back().items.push_back(c.text);
      } else {
        CompactRun r;
        r.type = "reasoning-chunks";
        r.time0 = c.time_ms;
        r.last_time = c.time_ms;
        r.index = c.index;
        r.items.push_back(c.text);
        runs_.push_back(std::move(r));
      }
      break;
    }
    case StreamChunk::Kind::ReasoningSignature: {
      auto* blk = ensureBlock(c.index, ContentBlock::Type::Reasoning, "reasoning");
      if (blk == nullptr) break;
      // Anthropic 按多段 signature_delta 追加，Gemini 携带完整 thoughtSignature 覆盖
      if (c.replace_signature) {
        blk->signature = c.text;
        blk->reasoning_redacted = c.reasoning_redacted;
      } else {
        blk->signature.append(c.text);
        if (c.reasoning_redacted) blk->reasoning_redacted = true;
      }
      break;
    }
    case StreamChunk::Kind::ToolCallStart: {
      auto* blk = ensureBlock(c.index, ContentBlock::Type::ToolCall, "tool-call");
      if (blk == nullptr) break;
      blk->type = ContentBlock::Type::ToolCall;
      if (!c.call_id.empty()) blk->tool_call_id = c.call_id;
      if (!c.tool_name.empty()) blk->tool_name = c.tool_name;
      // 工具名首帧即记入 tool-call-chunks，确保无参或首帧仅含函数名的工具调用步也能准确记录首 Token 时刻
      if (!blk->tool_call_id.empty() && !c.tool_name.empty()) {
        const bool already_tracked =
            !runs_.empty() && runs_.back().type == "tool-call-chunks" && runs_.back().index == c.index &&
            runs_.back().id == blk->tool_call_id && runs_.back().name == blk->tool_name;
        if (!already_tracked) {
          CompactRun r;
          r.type = "tool-call-chunks";
          r.time0 = c.time_ms;
          r.last_time = c.time_ms;
          r.index = c.index;
          r.id = blk->tool_call_id;
          r.name = blk->tool_name;
          r.items.emplace_back();
          runs_.push_back(std::move(r));
        }
      }
      break;
    }
    case StreamChunk::Kind::ToolCallDelta: {
      auto* blk = ensureBlock(c.index, ContentBlock::Type::ToolCall, "tool-call");
      if (blk == nullptr) break;
      blk->type = ContentBlock::Type::ToolCall;
      if (!c.call_id.empty()) blk->tool_call_id = c.call_id;
      if (!c.tool_name.empty()) blk->tool_name = c.tool_name;
      blk->tool_arguments.append(c.text);

      if (!blk->tool_call_id.empty()) {
        if (!runs_.empty() && runs_.back().type == "tool-call-chunks" && runs_.back().index == c.index &&
            runs_.back().id == blk->tool_call_id && runs_.back().name == blk->tool_name) {
          if (runs_.back().items.size() == 1 && runs_.back().items[0].empty() && c.time_ms == runs_.back().time0) {
            runs_.back().items[0] = c.text;
          } else {
            runs_.back().dt.push_back(std::max<int64_t>(0, c.time_ms - runs_.back().last_time));
            runs_.back().last_time = std::max(runs_.back().last_time, c.time_ms);
            runs_.back().items.push_back(c.text);
          }
        } else {
          CompactRun r;
          r.type = "tool-call-chunks";
          r.time0 = c.time_ms;
          r.last_time = c.time_ms;
          r.index = c.index;
          r.id = blk->tool_call_id;
          r.name = blk->tool_name;
          r.items.push_back(c.text);
          runs_.push_back(std::move(r));
        }
      } else {
        // id 为空的 tool-call-delta 禁止进入 tool-call-chunks，退化为原始 chunk
        CompactRun r;
        r.type = "chunk";
        r.time0 = c.time_ms;
        r.raw_chunk = {
            {"type", "tool-call-delta"},
            {"index", c.index},
            {"id", blk->tool_call_id},
            {"argumentsDelta", c.text},
        };
        if (!blk->tool_name.empty()) r.raw_chunk["name"] = blk->tool_name;
        runs_.push_back(std::move(r));
      }
      break;
    }
    case StreamChunk::Kind::ToolCallEnd: {
      // 在 finish 前统一输出 block-end，不单独写 tool-call-end
      break;
    }
    case StreamChunk::Kind::Usage: {
      if (c.usage.has_value()) {
        usage_ = c.usage;
        CompactRun r;
        r.type = "chunk";
        r.time0 = c.time_ms;
        r.raw_chunk = {{"type", "usage"}, {"usage", usageToJson(*c.usage)}};
        runs_.push_back(std::move(r));
      }
      break;
    }
    case StreamChunk::Kind::FinishReason: {
      finish_reason_ = c.finish_reason;
      finish_max_tokens_ = c.finish_max_tokens;
      std::string kind_str = "stop";
      if (c.finish_reason == "tool_calls" || c.finish_reason == "tool-calls" || c.finish_reason == "tool_use") {
        kind_str = "tool-calls";
      } else if (c.finish_reason == "length" || c.finish_reason == "max_tokens" || c.finish_reason == "max-tokens") {
        kind_str = "max-tokens";
      }
      CompactRun r;
      r.type = "chunk";
      r.time0 = c.time_ms;
      r.raw_chunk = {{"type", "finish"}, {"reason", {{"kind", kind_str}}}};
      if (kind_str == "max-tokens" && c.finish_max_tokens.has_value()) {
        r.raw_chunk["reason"]["maxTokens"] = *c.finish_max_tokens;
      }
      runs_.push_back(std::move(r));
      break;
    }
  }
}

nlohmann::json AssistantStreamAccumulator::compactRecordsJson() const {
  nlohmann::json arr = nlohmann::json::array();
  bool emitted_block_ends = false;
  int64_t last_t = 0;

  auto emitBlockEnds = [&](int64_t t) {
    if (emitted_block_ends) return;
    emitted_block_ends = true;
    for (size_t i = 0; i < blocks_.size(); ++i) {
      const auto& b = blocks_[i];
      nlohmann::json blk_json;
      if (b.type == ContentBlock::Type::Text) {
        if (b.text.empty()) continue;
        blk_json = {{"type", "text"}, {"text", b.text}};
      } else if (b.type == ContentBlock::Type::Reasoning) {
        if (b.text.empty() && b.signature.empty()) continue;
        blk_json = {{"type", "reasoning"}, {"text", b.text}};
        if (!b.signature.empty()) blk_json["signature"] = b.signature;
        if (b.reasoning_redacted) blk_json["redacted"] = true;
      } else if (b.type == ContentBlock::Type::ToolCall) {
        if (b.tool_name.empty()) continue;
        blk_json = {
            {"type", "tool-call"},
            {"id", b.tool_call_id},
            {"name", b.tool_name},
            {"arguments", b.tool_arguments},
        };
        if (!b.signature.empty()) blk_json["signature"] = b.signature;
      } else {
        continue;
      }
      arr.push_back({
          {"type", "chunk"},
          {"time", t},
          {"chunk", {{"type", "block-end"}, {"index", static_cast<int>(i)}, {"block", std::move(blk_json)}}},
      });
    }
  };

  for (const auto& r : runs_) {
    last_t = std::max(last_t, std::max(r.time0, r.last_time));
    if (r.type == "text-chunks" || r.type == "reasoning-chunks") {
      if (r.items.empty()) continue;
      arr.push_back({
          {"type", r.type},
          {"time0", r.time0},
          {"index", r.index},
          {"dt", r.dt},
          {"texts", r.items},
      });
    } else if (r.type == "tool-call-chunks") {
      if (r.items.empty() || r.id.empty()) continue;
      nlohmann::json obj = {
          {"type", "tool-call-chunks"},
          {"time0", r.time0},
          {"index", r.index},
          {"dt", r.dt},
          {"id", r.id},
          {"args", r.items},
      };
      if (!r.name.empty()) obj["name"] = r.name;
      arr.push_back(std::move(obj));
    } else {
      if (r.raw_chunk.is_object()) {
        const std::string ct = r.raw_chunk.value("type", std::string{});
        if (ct == "usage" || ct == "finish") {
          emitBlockEnds(r.time0);
        }
      }
      arr.push_back({
          {"type", "chunk"},
          {"time", r.time0},
          {"chunk", r.raw_chunk},
      });
    }
  }
  if (!emitted_block_ends && !blocks_.empty()) {
    emitBlockEnds(last_t);
  }
  return arr;
}

std::vector<ContentBlock> AssistantStreamAccumulator::assembledBlocks() const {
  std::vector<ContentBlock> out;
  for (const auto& b : blocks_) {
    if (b.type == ContentBlock::Type::Text && b.text.empty()) continue;
    if (b.type == ContentBlock::Type::Reasoning && b.text.empty() && b.signature.empty()) continue;
    if (b.type == ContentBlock::Type::ToolCall && b.tool_name.empty()) continue;
    out.push_back(b);
  }
  return out;
}

bool AssistantStreamAccumulator::hasVisibleContent() const noexcept {
  for (const auto& b : blocks_) {
    if ((b.type == ContentBlock::Type::Text || b.type == ContentBlock::Type::Reasoning) && !b.text.empty()) {
      return true;
    }
  }
  return false;
}

int64_t estimateTokens(std::string_view text) noexcept {
  int64_t ascii = 0;
  int64_t non_ascii = 0;
  for (unsigned char c : text) {
    if (c < 0x80) ++ascii;
    else ++non_ascii;
  }
  // UTF-8 CJK 每字符 3 字节约占 1–1.5 token，ASCII 约 4 字节 1 token
  return (ascii + 3) / 4 + (non_ascii + 2) / 3;
}

int64_t estimateImageBlockTokens(const ContentBlock& b, bool model_supports_images) noexcept {
  // 非多模态路由或已卸载图片仅计文本句柄 Token，不计视觉 Token
  constexpr int64_t kHandleTextTokens = 24;
  if (!model_supports_images || b.image_offloaded) {
    return kHandleTextTokens;
  }
  if (b.image_width <= 0 || b.image_height <= 0) {
    return 1024 + kHandleTextTokens;
  }
  // 限制最大缩放边（1568px）后按 28x28 视觉 patch 估算并裁剪到合理区间 [256, 2800]
  double w = static_cast<double>(b.image_width);
  double h = static_cast<double>(b.image_height);
  const double longest = (w > h) ? w : h;
  if (longest > 1568.0) {
    const double scale = 1568.0 / longest;
    w *= scale;
    h *= scale;
  }
  const int64_t patches = static_cast<int64_t>(((w + 27.0) / 28.0)) * static_cast<int64_t>(((h + 27.0) / 28.0));
  const int64_t visual = std::clamp<int64_t>(patches, 256, 2800);
  return visual + kHandleTextTokens;
}

int64_t estimateMessageTokens(const Message& msg, bool model_supports_images) noexcept {
  int64_t total = 8;
  for (const auto& b : msg.content) {
    switch (b.type) {
      case ContentBlock::Type::Text:
      case ContentBlock::Type::Reasoning:
        total += estimateTokens(b.text);
        break;
      case ContentBlock::Type::ToolCall:
        total += estimateTokens(b.tool_name) + estimateTokens(b.tool_arguments) + 12;
        break;
      case ContentBlock::Type::Image:
        total += estimateImageBlockTokens(b, model_supports_images);
        break;
      case ContentBlock::Type::File:
        // 直接按确定性只读文件句柄文本估算 Token，消除上层估算抵消魔数
        total += estimateTokens(fileHandleText(b, std::nullopt));
        break;
      case ContentBlock::Type::ToolAddition:
      case ContentBlock::Type::ToolRemoval:
        total += 16;
        break;
    }
  }
  return total;
}

nlohmann::json messageToJson(const Message& msg) {
  const char* role_str = "user";
  switch (msg.role) {
    case Message::Role::System:    role_str = "system"; break;
    case Message::Role::Developer: role_str = "developer"; break;
    case Message::Role::User:      role_str = "user"; break;
    case Message::Role::Assistant: role_str = "assistant"; break;
    case Message::Role::Tool:      role_str = "tool"; break;
  }

  nlohmann::json content = nlohmann::json::array();
  for (const auto& b : msg.content) {
    switch (b.type) {
      case ContentBlock::Type::Text:
        content.push_back({{"type", "text"}, {"text", b.text}});
        break;
      case ContentBlock::Type::Reasoning: {
        nlohmann::json obj = {{"type", "reasoning"}, {"text", b.text}};
        if (!b.signature.empty()) obj["signature"] = b.signature;
        if (b.reasoning_redacted) obj["redacted"] = true;
        content.push_back(std::move(obj));
        break;
      }
      case ContentBlock::Type::ToolCall: {
        nlohmann::json obj = {
            {"type", "tool-call"},
            {"id", b.tool_call_id},
            {"name", b.tool_name},
            {"arguments", b.tool_arguments},
        };
        if (!b.signature.empty()) obj["signature"] = b.signature;
        content.push_back(std::move(obj));
        break;
      }
      case ContentBlock::Type::Image: {
        // 统一复用 compat::canonicalAttachmentId 输出 "sha256:" 前缀
        nlohmann::json att = {
            {"attachmentId", compat::canonicalAttachmentId(b.image_hash)},
            {"mediaType", b.image_media_type.empty() ? "image/png" : b.image_media_type},
            {"bytes", b.file_bytes > 0 ? b.file_bytes : 1},
            {"width", b.image_width > 0 ? b.image_width : 1},
            {"height", b.image_height > 0 ? b.image_height : 1},
        };
        if (!b.file_name.empty()) att["name"] = b.file_name;
        if (b.image_original_width > 0 && b.image_original_height > 0) {
          att["originalDimensions"] = {
              {"width", b.image_original_width},
              {"height", b.image_original_height},
          };
        }
        nlohmann::json blk = {{"type", "image"}, {"attachment", std::move(att)}};
        if (b.image_offloaded) blk["offloaded"] = true;
        content.push_back(std::move(blk));
        break;
      }
      case ContentBlock::Type::File: {
        nlohmann::json att = {
            {"attachmentId", compat::canonicalAttachmentId(b.image_hash)},
            {"name", b.file_name.empty() ? "file" : b.file_name},
            {"bytes", b.file_bytes >= 0 ? b.file_bytes : 0},
        };
        content.push_back({{"type", "file"}, {"attachment", std::move(att)}});
        break;
      }
      case ContentBlock::Type::ToolAddition:
        content.push_back({{"type", "tool-addition"}, {"toolName", b.tool_name}});
        break;
      case ContentBlock::Type::ToolRemoval:
        content.push_back({{"type", "tool-removal"}, {"toolName", b.tool_name}});
        break;
    }
  }

  const std::string msg_id = msg.id.empty() ? ("msg-" + crypto::randomUuidV4()) : msg.id;
  nlohmann::json src_json = msg.source;
  if (!src_json.is_object()) {
    switch (msg.role) {
      case Message::Role::System:
        src_json = {{"kind", "system-prompt"}};
        break;
      case Message::Role::Developer:
        src_json = {{"kind", "tool-update"}};
        break;
      case Message::Role::Assistant:
        src_json = {{"kind", "model"}, {"provider", "deepseek-official"}, {"model", "deepseek-chat"}};
        break;
      case Message::Role::Tool:
        src_json = {{"kind", "tool"}, {"callId", msg.tool_call_id}};
        break;
      case Message::Role::User:
      default:
        src_json = {{"kind", "user"}};
        break;
    }
  }

  nlohmann::json j = {
      {"id", msg_id},
      {"role", role_str},
      {"source", std::move(src_json)},
      {"content", std::move(content)},
  };
  if (msg.role == Message::Role::Tool) {
    // 严格遵循 V4 ToolResultMessage 结构：{ id, role, source, toolCallId, content, isError? }
    j["toolCallId"] = msg.tool_call_id;
    if (msg.is_error) {
      j["isError"] = true;
    }
  }
  return j;
}

Message messageFromJson(const nlohmann::json& j) {
  Message m;
  if (!j.is_object()) return m;
  if (j.contains("id") && j["id"].is_string()) m.id = j["id"].get<std::string>();
  if (j.contains("source") && j["source"].is_object()) m.source = j["source"];
  const std::string r = (j.contains("role") && j["role"].is_string()) ? j["role"].get<std::string>() : "user";
  if (r == "system") m.role = Message::Role::System;
  else if (r == "developer") m.role = Message::Role::Developer;
  else if (r == "assistant") m.role = Message::Role::Assistant;
  else if (r == "tool") m.role = Message::Role::Tool;
  else m.role = Message::Role::User;

  if (j.contains("toolCallId") && j["toolCallId"].is_string()) m.tool_call_id = j["toolCallId"].get<std::string>();
  if (j.contains("toolName") && j["toolName"].is_string()) m.tool_name = j["toolName"].get<std::string>();
  if (j.contains("isError") && j["isError"].is_boolean()) m.is_error = j["isError"].get<bool>();
  // 工具结果的调用标识与工具名保存在 source.callId / source.toolName 中
  if (m.source.is_object()) {
    if (m.tool_call_id.empty()) {
      if (m.source.contains("callId") && m.source["callId"].is_string()) {
        m.tool_call_id = m.source["callId"].get<std::string>();
      } else if (m.source.contains("toolCallId") && m.source["toolCallId"].is_string()) {
        m.tool_call_id = m.source["toolCallId"].get<std::string>();
      }
    }
    if (m.tool_name.empty()) {
      if (m.source.contains("toolName") && m.source["toolName"].is_string()) {
        m.tool_name = m.source["toolName"].get<std::string>();
      } else if (m.source.contains("name") && m.source["name"].is_string()) {
        m.tool_name = m.source["name"].get<std::string>();
      }
    }
    if (!m.is_error && m.source.contains("isError") && m.source["isError"].is_boolean()) {
      m.is_error = m.source["isError"].get<bool>();
    }
  }

  if (j.contains("content") && j["content"].is_string()) {
    ContentBlock b;
    b.type = ContentBlock::Type::Text;
    b.text = j["content"].get<std::string>();
    m.content.push_back(std::move(b));
  } else if (j.contains("content") && j["content"].is_array()) {
    for (const auto& item : j["content"]) {
      if (!item.is_object() || !item.contains("type") || !item["type"].is_string()) continue;
      const std::string t = item["type"].get<std::string>();
      ContentBlock b;
      if (t == "text") {
        b.type = ContentBlock::Type::Text;
        b.text_valid = item.contains("text") && item["text"].is_string();
        if (b.text_valid) b.text = item["text"].get<std::string>();
        m.content.push_back(std::move(b));
      } else if (t == "tool-result" || t == "tool_result") {
        // 兼容 V2/V3 历史格式（role: "user", content: [{ type: "tool-result", toolCallId, content, isError }]）
        m.role = Message::Role::Tool;
        if (item.contains("toolCallId") && item["toolCallId"].is_string()) {
          m.tool_call_id = item["toolCallId"].get<std::string>();
        }
        if (item.contains("isError") && item["isError"].is_boolean()) {
          m.is_error = item["isError"].get<bool>();
        }
        b.type = ContentBlock::Type::Text;
        if (item.contains("content") && item["content"].is_string()) {
          b.text = item["content"].get<std::string>();
        } else if (item.contains("content") && item["content"].is_array()) {
          for (const auto& sub : item["content"]) {
            if (sub.is_object() && sub.value("type", std::string{}) == "text" &&
                sub.contains("text") && sub["text"].is_string()) {
              if (!b.text.empty()) b.text.push_back('\n');
              b.text += sub["text"].get<std::string>();
            }
          }
        }
        m.content.push_back(std::move(b));
      } else if (t == "reasoning" || t == "thinking") {
        b.type = ContentBlock::Type::Reasoning;
        if (item.contains("text") && item["text"].is_string()) b.text = item["text"].get<std::string>();
        else if (item.contains("thinking") && item["thinking"].is_string()) b.text = item["thinking"].get<std::string>();
        else if (item.contains("reasoning") && item["reasoning"].is_string()) b.text = item["reasoning"].get<std::string>();
        if (item.contains("signature") && item["signature"].is_string()) b.signature = item["signature"].get<std::string>();
        if (item.contains("redacted") && item["redacted"].is_boolean()) b.reasoning_redacted = item["redacted"].get<bool>();
        m.content.push_back(std::move(b));
      } else if (t == "tool-call" || t == "tool_use" || t == "toolCall") {
        b.type = ContentBlock::Type::ToolCall;
        if (item.contains("id") && item["id"].is_string()) b.tool_call_id = item["id"].get<std::string>();
        else if (item.contains("toolCallId") && item["toolCallId"].is_string()) b.tool_call_id = item["toolCallId"].get<std::string>();
        if (item.contains("name") && item["name"].is_string()) b.tool_name = item["name"].get<std::string>();
        else if (item.contains("toolName") && item["toolName"].is_string()) b.tool_name = item["toolName"].get<std::string>();
        if (item.contains("arguments") && item["arguments"].is_string()) {
          b.tool_arguments = item["arguments"].get<std::string>();
        } else if (item.contains("arguments") && !item["arguments"].is_null()) {
          b.tool_arguments = item["arguments"].dump();
        } else if (item.contains("args") && item["args"].is_string()) {
          b.tool_arguments = item["args"].get<std::string>();
        } else if (item.contains("args") && !item["args"].is_null()) {
          b.tool_arguments = item["args"].dump();
        } else if (item.contains("input") && !item["input"].is_null()) {
          b.tool_arguments = item["input"].is_string() ? item["input"].get<std::string>() : item["input"].dump();
        }
        if (item.contains("signature") && item["signature"].is_string()) {
          b.signature = item["signature"].get<std::string>();
        }
        m.content.push_back(std::move(b));
      } else if (t == "image") {
        b.type = ContentBlock::Type::Image;
        if (item.contains("attachment") && item["attachment"].is_object()) {
          const auto& att = item["attachment"];
          if (att.contains("attachmentId") && att["attachmentId"].is_string()) {
            b.image_hash = att["attachmentId"].get<std::string>();
          } else if (att.contains("sha256") && att["sha256"].is_string()) {
            b.image_hash = att["sha256"].get<std::string>();
          }
          if (att.contains("mediaType") && att["mediaType"].is_string()) {
            b.image_media_type = att["mediaType"].get<std::string>();
          }
          if (att.contains("name") && att["name"].is_string()) {
            b.file_name = att["name"].get<std::string>();
          }
          if (att.contains("bytes") && att["bytes"].is_number_integer()) {
            b.file_bytes = att["bytes"].get<int64_t>();
          }
          if (att.contains("width") && att["width"].is_number_integer()) {
            b.image_width = att["width"].get<int>();
          }
          if (att.contains("height") && att["height"].is_number_integer()) {
            b.image_height = att["height"].get<int>();
          }
          if (att.contains("originalDimensions")) {
            const auto& original = att["originalDimensions"];
            if (original.is_object() &&
                original.contains("width") && original["width"].is_number_integer() &&
                original.contains("height") && original["height"].is_number_integer() &&
                original["width"].get<int>() > 0 && original["height"].get<int>() > 0) {
              b.image_original_width = original["width"].get<int>();
              b.image_original_height = original["height"].get<int>();
            } else {
              // 存在但畸形或非正数：用负值保留“不可渲染”事实，让图片卡回退通用文本
              b.image_original_width = -1;
              b.image_original_height = -1;
            }
          }
        }
        if (item.contains("offloaded") && item["offloaded"].is_boolean()) {
          b.image_offloaded = item["offloaded"].get<bool>();
        }
        m.content.push_back(std::move(b));
      } else if (t == "file") {
        b.type = ContentBlock::Type::File;
        if (item.contains("attachment") && item["attachment"].is_object()) {
          const auto& att = item["attachment"];
          if (att.contains("attachmentId") && att["attachmentId"].is_string()) {
            b.image_hash = att["attachmentId"].get<std::string>();
          } else if (att.contains("sha256") && att["sha256"].is_string()) {
            b.image_hash = att["sha256"].get<std::string>();
          }
          if (att.contains("name") && att["name"].is_string()) {
            b.file_name = att["name"].get<std::string>();
          }
          if (att.contains("mediaType") && att["mediaType"].is_string()) {
            b.image_media_type = att["mediaType"].get<std::string>();
          }
          if (att.contains("bytes") && att["bytes"].is_number_integer()) {
            b.file_bytes = att["bytes"].get<int64_t>();
          }
        }
        m.content.push_back(std::move(b));
      } else if (t == "tool-addition") {
        b.type = ContentBlock::Type::ToolAddition;
        if (item.contains("toolName") && item["toolName"].is_string()) {
          b.tool_name = item["toolName"].get<std::string>();
        }
        m.content.push_back(std::move(b));
      } else if (t == "tool-removal") {
        b.type = ContentBlock::Type::ToolRemoval;
        if (item.contains("toolName") && item["toolName"].is_string()) {
          b.tool_name = item["toolName"].get<std::string>();
        }
        m.content.push_back(std::move(b));
      }
    }
  }
  return m;
}

nlohmann::json usageToJson(const TokenUsage& u) {
  nlohmann::json j = {
      {"inputTokens", u.input_tokens},
      {"outputTokens", u.output_tokens},
  };
  if (u.total_tokens > 0) j["totalTokens"] = u.total_tokens;
  if (u.cache_read_tokens > 0) j["cacheReadTokens"] = u.cache_read_tokens;
  if (u.cache_write_tokens > 0) j["cacheWriteTokens"] = u.cache_write_tokens;
  if (u.reasoning_tokens > 0) j["reasoningTokens"] = u.reasoning_tokens;
  return j;
}

int64_t extractStreamFirstTokenMs(const nlohmann::json& stream) noexcept {
  if (!stream.is_array()) return -1;
  for (const auto& rec : stream) {
    if (!rec.is_object()) continue;
    const auto type_it = rec.find("type");
    if (type_it == rec.end() || !type_it->is_string()) continue;
    const std::string& rtype = type_it->get_ref<const std::string&>();
    if (rtype == "chunk") {
      const auto ch_it = rec.find("chunk");
      if (ch_it == rec.end() || !ch_it->is_object()) continue;
      const auto& ch = *ch_it;
      const auto ct_it = ch.find("type");
      if (ct_it == ch.end() || !ct_it->is_string()) continue;
      const std::string& ctype = ct_it->get_ref<const std::string&>();
      bool ok = false;
      if (ctype == "text-delta" || ctype == "reasoning-delta") {
        const auto t_it = ch.find("text");
        ok = (t_it != ch.end() && t_it->is_string() && !t_it->get_ref<const std::string&>().empty());
      } else if (ctype == "tool-call-delta") {
        const auto n_it = ch.find("name");
        const auto a_it = ch.find("argumentsDelta");
        const auto a2_it = ch.find("argsDelta");
        ok = (n_it != ch.end() && n_it->is_string() && !n_it->get_ref<const std::string&>().empty()) ||
             (a_it != ch.end() && a_it->is_string() && !a_it->get_ref<const std::string&>().empty()) ||
             (a2_it != ch.end() && a2_it->is_string() && !a2_it->get_ref<const std::string&>().empty());
      }
      if (ok) {
        const auto tm_it = rec.find("time");
        if (tm_it != rec.end() && tm_it->is_number_integer()) {
          return tm_it->get<int64_t>();
        }
      }
    } else if (rtype == "text-chunks" || rtype == "reasoning-chunks" || rtype == "tool-call-chunks") {
      const auto t0_it = rec.find("time0");
      if (t0_it == rec.end() || !t0_it->is_number_integer()) continue;
      const int64_t t0 = t0_it->get<int64_t>();
      if (rtype == "tool-call-chunks") {
        const auto n_it = rec.find("name");
        if (n_it != rec.end() && n_it->is_string() && !n_it->get_ref<const std::string&>().empty()) {
          return t0;
        }
      }
      const char* arr_key = (rtype == "tool-call-chunks") ? "args" : "texts";
      const auto arr_it = rec.find(arr_key);
      if (arr_it == rec.end() || !arr_it->is_array()) continue;
      const auto& frags = *arr_it;
      const auto dt_it = rec.find("dt");
      const nlohmann::json* dt = (dt_it != rec.end() && dt_it->is_array()) ? &(*dt_it) : nullptr;
      int64_t t = t0;
      for (size_t i = 0; i < frags.size(); ++i) {
        if (i > 0 && dt && (i - 1) < dt->size() && (*dt)[i - 1].is_number_integer()) {
          t += (*dt)[i - 1].get<int64_t>();
        }
        if (frags[i].is_string() && !frags[i].get_ref<const std::string&>().empty()) {
          return t;
        }
      }
    }
  }
  return -1;
}

}  // namespace dsh::llm
