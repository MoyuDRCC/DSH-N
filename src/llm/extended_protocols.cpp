#include "llm/extended_protocols.h"

#include "base/crypto.h"
#include "base/time_utils.h"
#include "llm/replay_transform.h"

#include <algorithm>
#include <chrono>
#include <cctype>
#include <cstdlib>
#include <ctime>
#include <iomanip>
#include <sstream>

namespace dsh::llm::detail {

namespace {

std::string trimCopy(std::string_view s) {
  while (!s.empty() && std::isspace(static_cast<unsigned char>(s.front()))) s.remove_prefix(1);
  while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back()))) s.remove_suffix(1);
  return std::string(s);
}

std::string lowerCopy(std::string_view s) {
  std::string out;
  out.reserve(s.size());
  for (char c : s) out.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
  return out;
}

bool containsInsensitive(std::string_view s, std::string_view needle) {
  return lowerCopy(s).find(lowerCopy(needle)) != std::string::npos;
}

std::string joinMessageText(const Message& m) {
  std::string text;
  for (const auto& b : m.content) {
    if (b.type != ContentBlock::Type::Text) continue;
    if (!text.empty()) text.push_back('\n');
    text += b.text;
  }
  return text;
}

std::string reasoningEffort(const ReasoningWireSpec& r) {
  if (r.mode == ReasoningWireSpec::Mode::Enable) return !r.wire_effort.empty() ? r.wire_effort : r.canonical_effort;
  if (r.mode == ReasoningWireSpec::Mode::Disable) return r.wire_effort;
  return {};
}

nlohmann::json parseArgsObject(std::string_view raw) {
  if (raw.empty()) return nlohmann::json::object();
  auto parsed = nlohmann::json::parse(raw, nullptr, false);
  return (parsed.is_object() || parsed.is_array()) ? parsed : nlohmann::json::object();
}

std::string dataUrl(std::string_view mime, std::string_view base64) {
  return "data:" + std::string(mime.empty() ? "image/png" : mime) + ";base64," + std::string(base64);
}

std::string mistralToolId(std::string_view raw) {
  std::string normalized;
  for (char c : raw) if (std::isalnum(static_cast<unsigned char>(c))) normalized.push_back(c);
  if (normalized.size() == 9) return normalized;
  const std::string hash = crypto::sha256Hex(normalized.empty() ? std::string(raw) : normalized);
  return hash.substr(0, 9);
}

std::string inspectSseEvent(const nlohmann::json& j, std::string_view fallback) {
  const auto it = j.find("type");
  return (it != j.end() && it->is_string()) ? it->get<std::string>() : std::string(fallback);
}

}  // namespace

nlohmann::json serializeMistralBodyEx(const GenerateRequest& req, const ReasoningWireSpec& reasoning) {
  const auto transformed = transformMessagesForTarget(req, TargetProtocol::OpenAiCompletions);
  std::unordered_map<std::string, std::string> tool_ids;
  auto normToolId = [&](const std::string& id) -> std::string {
    auto [it, inserted] = tool_ids.emplace(id, std::string{});
    if (inserted) it->second = mistralToolId(id);
    return it->second;
  };

  nlohmann::json messages = nlohmann::json::array();
  if (!req.system_prompt.empty()) messages.push_back({{"role", "system"}, {"content", req.system_prompt}});
  for (const auto& m : transformed.messages) {
    if (m.role == Message::Role::System) {
      const std::string text = joinMessageText(m);
      if (!text.empty()) messages.push_back({{"role", "system"}, {"content", text}});
    } else if (m.role == Message::Role::Assistant) {
      nlohmann::json parts = nlohmann::json::array();
      nlohmann::json calls = nlohmann::json::array();
      for (const auto& b : m.content) {
        if (b.type == ContentBlock::Type::Text && !b.text.empty()) {
          parts.push_back({{"type", "text"}, {"text", b.text}});
        } else if (b.type == ContentBlock::Type::Reasoning && !trimCopy(b.text).empty()) {
          parts.push_back({{"type", "thinking"}, {"thinking", nlohmann::json::array({{{"type", "text"}, {"text", b.text}}})}});
        } else if (b.type == ContentBlock::Type::ToolCall) {
          calls.push_back({{"id", normToolId(b.tool_call_id)}, {"type", "function"},
                           {"function", {{"name", b.tool_name}, {"arguments", b.tool_arguments.empty() ? "{}" : b.tool_arguments}}},
                           {"index", 0}});
        }
      }
      if (parts.empty() && calls.empty()) continue;
      nlohmann::json msg = {{"role", "assistant"}, {"prefix", false}};
      if (!parts.empty()) msg["content"] = std::move(parts);
      if (!calls.empty()) msg["tool_calls"] = std::move(calls);
      messages.push_back(std::move(msg));
    } else if (m.role == Message::Role::Tool) {
      nlohmann::json content = nlohmann::json::array();
      std::string text = joinMessageText(m);
      if (m.is_error && !text.empty()) text = "[tool error] " + text;
      if (!text.empty()) content.push_back({{"type", "text"}, {"text", text}});
      for (const auto& b : m.content) {
        if (b.type == ContentBlock::Type::Image && !b.text.empty()) {
          content.push_back({{"type", "image_url"}, {"image_url", dataUrl(b.image_media_type, b.text)}});
        }
      }
      if (content.empty()) content.push_back({{"type", "text"}, {"text", "(no tool output)"}});
      nlohmann::json msg = {{"role", "tool"}, {"tool_call_id", normToolId(m.tool_call_id)}, {"content", std::move(content)}};
      if (!m.tool_name.empty()) msg["name"] = m.tool_name;
      messages.push_back(std::move(msg));
    } else {
      std::string text = joinMessageText(m);
      bool has_image = false;
      for (const auto& b : m.content) {
        if (b.type == ContentBlock::Type::Image && !b.text.empty()) { has_image = true; break; }
      }
      if (!has_image) {
        if (!text.empty()) messages.push_back({{"role", "user"}, {"content", text}});
      } else {
        nlohmann::json content = nlohmann::json::array();
        if (!text.empty()) content.push_back({{"type", "text"}, {"text", text}});
        for (const auto& b : m.content) {
          if (b.type == ContentBlock::Type::Image && !b.text.empty()) {
            content.push_back({{"type", "image_url"}, {"image_url", dataUrl(b.image_media_type, b.text)}});
          }
        }
        messages.push_back({{"role", "user"}, {"content", std::move(content)}});
      }
    }
  }

  nlohmann::json body = {{"model", req.selection.model}, {"stream", true}, {"messages", std::move(messages)}};
  if (req.selection.max_tokens > 0) body["max_tokens"] = req.selection.max_tokens;
  if (req.selection.temperature.has_value()) body["temperature"] = *req.selection.temperature;
  const std::string effort = reasoningEffort(reasoning);
  if (!effort.empty()) body["reasoning_effort"] = effort;
  if (!req.tools.empty()) {
    nlohmann::json tools = nlohmann::json::array();
    for (const auto& t : req.tools) {
      tools.push_back({{"type", "function"},
                       {"function", {{"name", t.name}, {"description", t.description},
                                      {"parameters", t.input_schema}, {"strict", false}}}});
    }
    body["tools"] = std::move(tools);
  }
  if (req.deepseek_ext.session_id.size() > 0) {
    // Mistral 的提示缓存键会同步到 x-affinity 请求头（provider_registry 中补齐）。
    body["prompt_cache_key"] = req.deepseek_ext.session_id;
  }
  return body;
}

void handleMistralSseEvent(const net::SseEvent& ev, const ChunkCallback& on_chunk, MistralSseState& state) {
  const std::string data = trimCopy(ev.data);
  if (data.empty() || data == "[DONE]") return;
  auto parsed = nlohmann::json::parse(data, nullptr, false);
  if (parsed.is_discarded() || !parsed.is_object()) return;
  const nlohmann::json& j = parsed;
  const int64_t ts = nowEpochMs();
  if (j.contains("error") && j["error"].is_object()) {
    const auto& e = j["error"];
    state.stream_error = classifySseStreamError(jsonStrOr(e, "code"), jsonStrOr(e, "message", "Mistral stream error"));
    return;
  }
  if (j.contains("usage") && j["usage"].is_object()) {
    const auto& u = j["usage"];
    const int64_t prompt = jsonInt64Or(u, "prompt_tokens", 0);
    int64_t cached = 0;
    if (u.contains("prompt_tokens_details") && u["prompt_tokens_details"].is_object()) {
      cached = jsonInt64Or(u["prompt_tokens_details"], "cached_tokens", 0);
    }
    if (cached == 0 && u.contains("prompt_token_details") && u["prompt_token_details"].is_object()) {
      cached = jsonInt64Or(u["prompt_token_details"], "cached_tokens", 0);
    }
    if (cached == 0) cached = jsonInt64Or(u, "num_cached_tokens", jsonInt64Or(u, "numCachedTokens", 0));
    cached = std::clamp<int64_t>(cached, 0, prompt);
    TokenUsage tu;
    tu.input_tokens = prompt - cached;
    tu.output_tokens = jsonInt64Or(u, "completion_tokens", 0);
    tu.cache_read_tokens = cached;
    tu.total_tokens = jsonInt64Or(u, "total_tokens", tu.input_tokens + tu.output_tokens + cached);
    StreamChunk c;
    c.kind = StreamChunk::Kind::Usage;
    c.time_ms = ts;
    c.usage = tu;
    on_chunk(c);
  }
  if (!j.contains("choices") || !j["choices"].is_array() || j["choices"].empty()) return;
  const auto& ch = j["choices"][0];
  if (!ch.is_object()) return;
  if (ch.contains("delta") && ch["delta"].is_object()) {
    const auto& d = ch["delta"];
    auto emitText = [&](const std::string& txt) {
      if (txt.empty()) return;
      if (state.text_block_idx < 0) state.text_block_idx = state.next_block_idx++;
      StreamChunk c;
      c.kind = StreamChunk::Kind::TextDelta;
      c.time_ms = ts;
      c.index = state.text_block_idx;
      c.text = txt;
      on_chunk(c);
    };
    auto emitThinking = [&](const std::string& txt) {
      if (txt.empty()) return;
      if (state.reasoning_block_idx < 0) state.reasoning_block_idx = state.next_block_idx++;
      StreamChunk c;
      c.kind = StreamChunk::Kind::ReasoningDelta;
      c.time_ms = ts;
      c.index = state.reasoning_block_idx;
      c.text = txt;
      on_chunk(c);
    };
    if (d.contains("content")) {
      const auto& content = d["content"];
      if (content.is_string()) {
        emitText(content.get<std::string>());
      } else if (content.is_array()) {
        for (const auto& item : content) {
          if (item.is_string()) { emitText(item.get<std::string>()); continue; }
          if (!item.is_object()) continue;
          const std::string type = jsonStrOr(item, "type");
          if (type == "thinking") {
            std::string text;
            if (item.contains("thinking") && item["thinking"].is_array()) {
              for (const auto& part : item["thinking"]) text += jsonStrOr(part, "text");
            }
            emitThinking(text);
          } else if (type == "text") {
            emitText(jsonStrOr(item, "text"));
          }
        }
      }
    }
    const std::string rc = jsonStrOr(d, "reasoning_content");
    if (!rc.empty()) emitThinking(rc);
    if (d.contains("tool_calls") && d["tool_calls"].is_array()) {
      for (const auto& tc : d["tool_calls"]) {
        if (!tc.is_object()) continue;
        const int wire_idx = jsonIntOr(tc, "index", 0);
        auto it = state.tool_idx_map.find(wire_idx);
        const bool is_new = it == state.tool_idx_map.end();
        const int blk = is_new ? (state.tool_idx_map[wire_idx] = state.next_block_idx++) : it->second;
        std::string cid = jsonStrOr(tc, "id");
        if (cid.empty() || cid == "null") cid = mistralToolId("toolcall:" + std::to_string(wire_idx));
        std::string name;
        std::string args;
        bool args_is_object = false;
        if (tc.contains("function") && tc["function"].is_object()) {
          name = jsonStrOr(tc["function"], "name");
          const auto& a = tc["function"].contains("arguments") ? tc["function"]["arguments"] : nlohmann::json();
          if (a.is_string()) args = a.get<std::string>();
          else if (a.is_object() || a.is_array()) { args = a.dump(); args_is_object = true; }
        }
        if (is_new) {
          StreamChunk sc;
          sc.kind = StreamChunk::Kind::ToolCallStart;
          sc.time_ms = ts;
          sc.index = blk;
          sc.call_id = cid;
          sc.tool_name = name;
          on_chunk(sc);
        }
        if (!args.empty() || args_is_object) {
          StreamChunk dc;
          dc.kind = StreamChunk::Kind::ToolCallDelta;
          dc.time_ms = ts;
          dc.index = blk;
          dc.call_id = cid;
          dc.tool_name = name;
          dc.text = args;
          on_chunk(dc);
        }
      }
    }
  }
  const std::string raw_finish = jsonStrOr(ch, "finish_reason");
  if (!raw_finish.empty()) {
    StreamChunk c;
    c.kind = StreamChunk::Kind::FinishReason;
    c.time_ms = ts;
    c.finish_reason = raw_finish == "model_length" ? "length" : raw_finish;
    on_chunk(c);
  }
}

nlohmann::json serializeCodexBodyEx(const GenerateRequest& req, const ReasoningWireSpec& reasoning) {
  OpenAiWireOptions opts;
  opts.prompt_cache_key_mode = "enabled";
  nlohmann::json body = serializeOpenAiResponsesBodyEx(req, reasoning, opts);
  // Codex 后端固定要求：不落库、返回加密推理、低冗余文本、并行工具调用。
  body["store"] = false;
  body["stream"] = true;
  body["parallel_tool_calls"] = true;
  body["tool_choice"] = "auto";
  body["text"] = {{"verbosity", "low"}};
  body["include"] = nlohmann::json::array({"reasoning.encrypted_content"});
  if (body.contains("max_output_tokens") && body["max_output_tokens"].is_number_integer()) {
    body["max_output_tokens"] = std::max<int64_t>(16, body["max_output_tokens"].get<int64_t>());
  }
  // GPT-6.2+ 在 input 后追加 instructions 会破坏缓存复用，因此将系统提示移到首个 developer 条目。
  if (body.contains("instructions") && body["instructions"].is_string() && !body["instructions"].get<std::string>().empty()) {
    nlohmann::json developer = {{"type", "message"}, {"role", "developer"},
                               {"content", nlohmann::json::array({{{"type", "input_text"}, {"text", body["instructions"]}}})}};
    if (!body.contains("input") || !body["input"].is_array()) body["input"] = nlohmann::json::array();
    body["input"].insert(body["input"].begin(), std::move(developer));
    body.erase("instructions");
  }
  return body;
}

nlohmann::json serializePiMessagesBodyEx(const GenerateRequest& req, const ReasoningWireSpec& reasoning,
                                         std::string_view cache_retention) {
  const auto transformed = transformMessagesForTarget(req, TargetProtocol::OpenAiCompletions);
  nlohmann::json context = nlohmann::json::object();
  if (!req.system_prompt.empty()) context["systemPrompt"] = req.system_prompt;
  nlohmann::json messages = nlohmann::json::array();
  for (const auto& m : transformed.messages) {
    if (m.role == Message::Role::System) {
      const std::string text = joinMessageText(m);
      if (!text.empty()) messages.push_back({{"role", "system"}, {"content", text}, {"timestamp", 0}});
    } else if (m.role == Message::Role::Assistant) {
      nlohmann::json content = nlohmann::json::array();
      for (const auto& b : m.content) {
        if (b.type == ContentBlock::Type::Text) {
          nlohmann::json part = {{"type", "text"}, {"text", b.text}};
          if (!b.signature.empty()) part["textSignature"] = b.signature;
          content.push_back(std::move(part));
        } else if (b.type == ContentBlock::Type::Reasoning) {
          nlohmann::json part = {{"type", "thinking"}, {"thinking", b.text}};
          if (!b.signature.empty()) part["thinkingSignature"] = b.signature;
          content.push_back(std::move(part));
        } else if (b.type == ContentBlock::Type::ToolCall) {
          content.push_back({{"type", "toolCall"}, {"id", b.tool_call_id}, {"name", b.tool_name},
                             {"arguments", parseArgsObject(b.tool_arguments)}});
        }
      }
      if (content.empty()) continue;
      messages.push_back({{"role", "assistant"}, {"content", std::move(content)}, {"timestamp", 0}});
    } else if (m.role == Message::Role::Tool) {
      nlohmann::json content = nlohmann::json::array();
      for (const auto& b : m.content) {
        if (b.type == ContentBlock::Type::Text) content.push_back({{"type", "text"}, {"text", b.text}});
        else if (b.type == ContentBlock::Type::Image && !b.text.empty()) {
          content.push_back({{"type", "image"}, {"data", b.text}, {"mimeType", b.image_media_type}});
        }
      }
      nlohmann::json msg = {{"role", "toolResult"}, {"toolCallId", m.tool_call_id}, {"toolName", m.tool_name},
                            {"content", std::move(content)}, {"isError", m.is_error}, {"timestamp", 0}};
      messages.push_back(std::move(msg));
    } else {
      nlohmann::json content = nlohmann::json::array();
      for (const auto& b : m.content) {
        if (b.type == ContentBlock::Type::Text && !b.text.empty()) content.push_back({{"type", "text"}, {"text", b.text}});
        else if (b.type == ContentBlock::Type::Image && !b.text.empty()) {
          content.push_back({{"type", "image"}, {"data", b.text}, {"mimeType", b.image_media_type}});
        }
      }
      if (content.empty()) continue;
      messages.push_back({{"role", "user"}, {"content", std::move(content)}, {"timestamp", 0}});
    }
  }
  context["messages"] = std::move(messages);
  if (!req.tools.empty()) {
    nlohmann::json tools = nlohmann::json::array();
    for (const auto& t : req.tools) {
      tools.push_back({{"name", t.name}, {"description", t.description}, {"parameters", t.input_schema}});
    }
    context["tools"] = std::move(tools);
  }
  nlohmann::json options = nlohmann::json::object();
  if (req.selection.max_tokens > 0) options["maxTokens"] = req.selection.max_tokens;
  if (req.selection.temperature.has_value()) options["temperature"] = *req.selection.temperature;
  const std::string effort = reasoningEffort(reasoning);
  if (!effort.empty()) options["reasoning"] = effort;
  std::string retention(cache_retention);
  if (retention.empty()) {
    const char* env = std::getenv("PI_CACHE_RETENTION");
    if (env != nullptr && std::string_view(env) == "long") retention = "long";
  }
  if (!retention.empty()) options["cacheRetention"] = retention;
  if (!req.deepseek_ext.session_id.empty()) options["sessionId"] = req.deepseek_ext.session_id;
  return {{"model", req.selection.model}, {"context", std::move(context)}, {"options", std::move(options)}};
}

void handlePiMessagesSseEvent(const net::SseEvent& ev, const ChunkCallback& on_chunk, PiMessagesSseState& state) {
  const std::string data = trimCopy(ev.data);
  if (data.empty() || data == "[DONE]") return;
  auto parsed = nlohmann::json::parse(data, nullptr, false);
  if (parsed.is_discarded() || !parsed.is_object()) return;
  const nlohmann::json& j = parsed;
  const int64_t ts = nowEpochMs();
  const std::string type = inspectSseEvent(j, ev.event);
  const int idx = jsonIntOr(j, "contentIndex", 0);
  if (type == "text_delta" || type == "thinking_delta") {
    StreamChunk c;
    c.kind = type == "text_delta" ? StreamChunk::Kind::TextDelta : StreamChunk::Kind::ReasoningDelta;
    c.time_ms = ts;
    c.index = idx;
    c.text = jsonStrOr(j, "delta");
    if (!c.text.empty()) on_chunk(c);
  } else if (type == "thinking_end") {
    const std::string sig = jsonStrOr(j, "contentSignature");
    if (!sig.empty()) {
      StreamChunk c;
      c.kind = StreamChunk::Kind::ReasoningSignature;
      c.time_ms = ts;
      c.index = idx;
      c.text = sig;
      c.replace_signature = true;
      on_chunk(c);
    }
  } else if (type == "toolcall_start") {
    StreamChunk c;
    c.kind = StreamChunk::Kind::ToolCallStart;
    c.time_ms = ts;
    c.index = idx;
    c.call_id = jsonStrOr(j, "id");
    c.tool_name = jsonStrOr(j, "toolName");
    state.tool_args_emitted[idx] = false;
    on_chunk(c);
  } else if (type == "toolcall_delta") {
    const std::string delta = jsonStrOr(j, "delta");
    if (!delta.empty()) {
      state.tool_args_emitted[idx] = true;
      StreamChunk c;
      c.kind = StreamChunk::Kind::ToolCallDelta;
      c.time_ms = ts;
      c.index = idx;
      c.text = delta;
      on_chunk(c);
    }
  } else if (type == "toolcall_end") {
    if (!state.tool_args_emitted[idx] && j.contains("toolCall") && j["toolCall"].is_object() &&
        j["toolCall"].contains("arguments") && (j["toolCall"]["arguments"].is_object() || j["toolCall"]["arguments"].is_array())) {
      StreamChunk c;
      c.kind = StreamChunk::Kind::ToolCallDelta;
      c.time_ms = ts;
      c.index = idx;
      c.text = j["toolCall"]["arguments"].dump();
      on_chunk(c);
    }
  } else if (type == "done" || type == "error") {
    const auto& u = j.contains("usage") && j["usage"].is_object() ? j["usage"] : nlohmann::json::object();
    TokenUsage tu;
    tu.input_tokens = jsonInt64Or(u, "input", 0);
    tu.output_tokens = jsonInt64Or(u, "output", 0);
    tu.cache_read_tokens = jsonInt64Or(u, "cacheRead", 0);
    tu.cache_write_tokens = jsonInt64Or(u, "cacheWrite", 0);
    tu.reasoning_tokens = jsonInt64Or(u, "reasoning", 0);
    tu.total_tokens = jsonInt64Or(u, "totalTokens", tu.input_tokens + tu.output_tokens + tu.cache_read_tokens + tu.cache_write_tokens);
    if (!u.empty()) {
      StreamChunk uc;
      uc.kind = StreamChunk::Kind::Usage;
      uc.time_ms = ts;
      uc.usage = tu;
      on_chunk(uc);
    }
    if (type == "error") {
      state.stream_error = classifySseStreamError(jsonStrOr(j, "code"), jsonStrOr(j, "errorMessage", "pi-messages stream error"));
      return;
    }
    std::string reason = jsonStrOr(j, "reason", "stop");
    if (reason == "toolUse") reason = "tool_calls";
    else if (reason == "length") reason = "length";
    else if (reason == "stop") reason = "stop";
    StreamChunk fc;
    fc.kind = StreamChunk::Kind::FinishReason;
    fc.time_ms = ts;
    fc.finish_reason = reason;
    on_chunk(fc);
  }
}

nlohmann::json serializeGoogleInteractionsBodyEx(const GenerateRequest& req, const ReasoningWireSpec& reasoning) {
  const auto transformed = transformMessagesForTarget(req, TargetProtocol::OpenAiCompletions);
  std::string system = req.system_prompt;
  nlohmann::json steps = nlohmann::json::array();
  for (const auto& m : transformed.messages) {
    if (m.role == Message::Role::System) {
      const std::string text = joinMessageText(m);
      if (!text.empty()) { if (!system.empty()) system += "\n\n"; system += text; }
      continue;
    }
    if (m.role == Message::Role::User || m.role == Message::Role::Developer) {
      nlohmann::json content = nlohmann::json::array();
      for (const auto& b : m.content) {
        if (b.type == ContentBlock::Type::Text && !b.text.empty()) content.push_back({{"type", "text"}, {"text", b.text}});
        else if (b.type == ContentBlock::Type::Image && !b.text.empty()) {
          content.push_back({{"type", "image"}, {"mime_type", b.image_media_type.empty() ? "image/png" : b.image_media_type},
                             {"data", b.text}});
        }
      }
      if (!content.empty()) steps.push_back({{"type", "user_input"}, {"content", std::move(content)}});
    } else if (m.role == Message::Role::Assistant) {
      bool signed_thought = false;
      for (const auto& b : m.content) {
        if (b.type == ContentBlock::Type::Reasoning) {
          nlohmann::json step = {{"type", "thought"}};
          if (!b.signature.empty()) { step["signature"] = b.signature; signed_thought = true; }
          if (!trimCopy(b.text).empty()) {
            step["summary"] = nlohmann::json::array({{{"type", "text"}, {"text", b.text}}});
          }
          steps.push_back(std::move(step));
        } else if (b.type == ContentBlock::Type::Text) {
          if (b.text.empty()) continue;
          nlohmann::json text = {{"type", "text"}, {"text", b.text}};
          if (!steps.empty() && steps.back().value("type", std::string{}) == "model_output") {
            steps.back()["content"].push_back(std::move(text));
          } else {
            steps.push_back({{"type", "model_output"}, {"content", nlohmann::json::array({std::move(text)})}});
          }
        } else if (b.type == ContentBlock::Type::ToolCall) {
          // Gemini 要求本轮工具调用前存在已签名的 thought 步骤；缺失时使用官方哨兵签名。
          if (!signed_thought) {
            steps.push_back({{"type", "thought"}, {"signature", "skip_thought_signature_validator"}});
            signed_thought = true;
          }
          steps.push_back({{"type", "function_call"}, {"id", b.tool_call_id}, {"name", b.tool_name},
                           {"arguments", parseArgsObject(b.tool_arguments)}});
        }
      }
    } else if (m.role == Message::Role::Tool) {
      std::string text = joinMessageText(m);
      nlohmann::json images = nlohmann::json::array();
      for (const auto& b : m.content) {
        if (b.type == ContentBlock::Type::Image && !b.text.empty()) {
          images.push_back({{"type", "image"}, {"mime_type", b.image_media_type.empty() ? "image/png" : b.image_media_type},
                            {"data", b.text}});
        }
      }
      nlohmann::json step = {{"type", "function_result"}, {"call_id", m.tool_call_id}, {"name", m.tool_name}};
      if (!images.empty()) {
        nlohmann::json result = nlohmann::json::array();
        if (!text.empty()) result.push_back({{"type", "text"}, {"text", text}});
        for (auto& img : images) result.push_back(std::move(img));
        step["result"] = std::move(result);
      } else {
        step["result"] = text;
      }
      if (m.is_error) step["is_error"] = true;
      steps.push_back(std::move(step));
    }
  }
  nlohmann::json body = {{"model", req.selection.model}, {"store", false}, {"stream", true}, {"input", std::move(steps)}};
  if (!system.empty()) body["system_instruction"] = system;
  if (!req.tools.empty()) {
    nlohmann::json tools = nlohmann::json::array();
    for (const auto& t : req.tools) {
      tools.push_back({{"type", "function"}, {"name", t.name}, {"description", t.description},
                       {"parameters", t.input_schema}});
    }
    body["tools"] = std::move(tools);
  }
  nlohmann::json gen = nlohmann::json::object();
  const std::string effort = reasoningEffort(reasoning);
  if (!effort.empty() && reasoning.mode != ReasoningWireSpec::Mode::Disable) {
    gen["thinking_level"] = effort;
    gen["thinking_summaries"] = "auto";
  }
  if (req.selection.max_tokens > 0) gen["max_output_tokens"] = req.selection.max_tokens;
  if (!gen.empty()) body["generation_config"] = std::move(gen);
  return body;
}

void handleGoogleInteractionsSseEvent(const net::SseEvent& ev, const ChunkCallback& on_chunk,
                                      GoogleInteractionsSseState& state) {
  const std::string data = trimCopy(ev.data);
  if (data.empty() || data == "[DONE]") return;
  auto parsed = nlohmann::json::parse(data, nullptr, false);
  if (parsed.is_discarded() || !parsed.is_object()) return;
  const nlohmann::json& j = parsed;
  const int64_t ts = nowEpochMs();
  const std::string type = jsonStrOr(j, "event_type", ev.event);
  if (type == "step.start") {
    const int wire_idx = jsonIntOr(j, "index", 0);
    const auto& step = j.contains("step") && j["step"].is_object() ? j["step"] : nlohmann::json::object();
    const std::string step_type = jsonStrOr(step, "type");
    if (step_type == "thought") {
      const int blk = state.next_block_idx++;
      state.step_to_block[wire_idx] = blk;
      const std::string sig = jsonStrOr(step, "signature");
      if (!sig.empty()) {
        StreamChunk sc;
        sc.kind = StreamChunk::Kind::ReasoningSignature;
        sc.time_ms = ts;
        sc.index = blk;
        sc.text = sig;
        sc.replace_signature = true;
        on_chunk(sc);
      }
    } else if (step_type == "model_output") {
      state.step_to_block[wire_idx] = state.next_block_idx++;
    } else if (step_type == "function_call") {
      const int blk = state.next_block_idx++;
      state.step_to_block[wire_idx] = blk;
      state.tool_args_emitted[wire_idx] = false;
      StreamChunk sc;
      sc.kind = StreamChunk::Kind::ToolCallStart;
      sc.time_ms = ts;
      sc.index = blk;
      sc.call_id = jsonStrOr(step, "id");
      sc.tool_name = jsonStrOr(step, "name");
      on_chunk(sc);
    }
  } else if (type == "step.delta") {
    const int wire_idx = jsonIntOr(j, "index", 0);
    auto it = state.step_to_block.find(wire_idx);
    if (it == state.step_to_block.end() || !j.contains("delta") || !j["delta"].is_object()) return;
    const auto& delta = j["delta"];
    const std::string dtype = jsonStrOr(delta, "type");
    if (dtype == "text" || dtype == "thought_summary") {
      std::string text = jsonStrOr(delta, "text");
      if (dtype == "thought_summary") {
        if (delta.contains("content") && delta["content"].is_object()) text = jsonStrOr(delta["content"], "text");
      }
      if (!text.empty()) {
        StreamChunk c;
        c.kind = dtype == "text" ? StreamChunk::Kind::TextDelta : StreamChunk::Kind::ReasoningDelta;
        c.time_ms = ts;
        c.index = it->second;
        c.text = text;
        on_chunk(c);
      }
    } else if (dtype == "thought_signature") {
      const std::string sig = jsonStrOr(delta, "signature");
      if (!sig.empty()) {
        StreamChunk c;
        c.kind = StreamChunk::Kind::ReasoningSignature;
        c.time_ms = ts;
        c.index = it->second;
        c.text = sig;
        c.replace_signature = false;
        on_chunk(c);
      }
    } else if (dtype == "arguments_delta") {
      const std::string args = jsonStrOr(delta, "arguments");
      if (!args.empty()) {
        state.tool_args_emitted[wire_idx] = true;
        StreamChunk c;
        c.kind = StreamChunk::Kind::ToolCallDelta;
        c.time_ms = ts;
        c.index = it->second;
        c.text = args;
        on_chunk(c);
      }
    }
  } else if (type == "step.stop") {
    const int wire_idx = jsonIntOr(j, "index", 0);
    auto it = state.step_to_block.find(wire_idx);
    if (it == state.step_to_block.end()) return;
    if (state.tool_args_emitted.count(wire_idx) && !state.tool_args_emitted[wire_idx]) {
      StreamChunk c;
      c.kind = StreamChunk::Kind::ToolCallDelta;
      c.time_ms = ts;
      c.index = it->second;
      c.text = "{}";
      on_chunk(c);
      state.tool_args_emitted[wire_idx] = true;
    }
  } else if (type == "interaction.completed") {
    state.completed = true;
    const auto& interaction = j.contains("interaction") && j["interaction"].is_object() ? j["interaction"] : nlohmann::json::object();
    if (interaction.contains("usage") && interaction["usage"].is_object()) {
      const auto& u = interaction["usage"];
      const int64_t cached = jsonInt64Or(u, "total_cached_tokens", 0);
      const int64_t thought = jsonInt64Or(u, "total_thought_tokens", 0);
      TokenUsage tu;
      tu.input_tokens = std::max<int64_t>(0, jsonInt64Or(u, "total_input_tokens", 0) - cached);
      tu.output_tokens = jsonInt64Or(u, "total_output_tokens", 0) + thought;
      tu.cache_read_tokens = cached;
      tu.reasoning_tokens = thought;
      tu.total_tokens = jsonInt64Or(u, "total_tokens", tu.input_tokens + tu.output_tokens + cached);
      StreamChunk uc;
      uc.kind = StreamChunk::Kind::Usage;
      uc.time_ms = ts;
      uc.usage = tu;
      on_chunk(uc);
    }
    const std::string status = jsonStrOr(interaction, "status");
    std::string reason = "error";
    if (status == "completed") reason = "stop";
    else if (status == "requires_action") reason = "tool_calls";
    else if (status == "incomplete") reason = "length";
    StreamChunk fc;
    fc.kind = StreamChunk::Kind::FinishReason;
    fc.time_ms = ts;
    fc.finish_reason = reason;
    on_chunk(fc);
    if (reason == "error") {
      state.stream_error = Error::make(ErrorDomain::Llm, "SERVER", "Interaction ended with status " + status, true);
    }
  } else if (type == "error") {
    std::string msg = "Google stream error";
    if (j.contains("error") && j["error"].is_object()) msg = jsonStrOr(j["error"], "message", msg);
    state.stream_error = classifySseStreamError("", std::move(msg));
  }
}

namespace {

bool isClaudeModel(std::string_view id, std::string_view name) {
  const std::string combined = lowerCopy(id) + " " + lowerCopy(name);
  return combined.find("claude") != std::string::npos;
}

bool supportsAdaptiveThinking(std::string_view id, std::string_view name) {
  const std::string combined = lowerCopy(id) + " " + lowerCopy(name);
  for (const char* token : {"opus-4-6", "opus-4-7", "opus-4-8", "opus-5", "sonnet-4-6", "sonnet-5", "haiku-5", "fable-5"}) {
    if (combined.find(token) != std::string::npos) return true;
  }
  return false;
}

nlohmann::json bedrockImageBlock(const ContentBlock& b) {
  const std::string mime = lowerCopy(b.image_media_type);
  const char* format = "png";
  if (mime == "image/jpeg" || mime == "image/jpg") format = "jpeg";
  else if (mime == "image/gif") format = "gif";
  else if (mime == "image/webp") format = "webp";
  return {{"image", {{"format", format}, {"source", {{"bytes", b.text}}}}}};
}

std::string bedrockToolId(std::string_view raw) {
  std::string out;
  for (char c : raw) {
    if (std::isalnum(static_cast<unsigned char>(c)) || c == '_' || c == '-') out.push_back(c);
    else out.push_back('_');
  }
  if (out.size() > 64) out.resize(64);
  return out;
}

std::string bedrockModelText(const Message& m) {
  std::string text;
  for (const auto& b : m.content) {
    if (b.type != ContentBlock::Type::Text) continue;
    if (!text.empty()) text.push_back('\n');
    text += b.text;
  }
  return text;
}

}  // namespace

nlohmann::json serializeBedrockBodyEx(const GenerateRequest& req, const ReasoningWireSpec& reasoning,
                                      const compat::ThinkingBudgets& budgets, std::string_view model_id,
                                      std::string_view model_name, std::string_view cache_retention) {
  const auto transformed = transformMessagesForTarget(req, TargetProtocol::OpenAiCompletions);
  std::unordered_map<std::string, std::string> id_map;
  auto normId = [&](const std::string& id) -> std::string {
    auto [it, inserted] = id_map.emplace(id, std::string{});
    if (inserted) it->second = bedrockToolId(id);
    return it->second;
  };
  const bool claude = isClaudeModel(model_id, model_name);
  const bool caching = cache_retention != "none" && claude &&
                       (containsInsensitive(model_id, "claude") &&
                        (containsInsensitive(model_id, "fable-5") || containsInsensitive(model_id, "opus-5") ||
                         containsInsensitive(model_id, "sonnet-5") || containsInsensitive(model_id, "haiku-5") ||
                         containsInsensitive(model_id, "-4-") || containsInsensitive(model_id, "claude-3-7-sonnet") ||
                         containsInsensitive(model_id, "claude-3-5-haiku")));
  nlohmann::json system = nlohmann::json::array();
  auto pushSystem = [&](const std::string& text) {
    const std::string clean = trimCopy(text);
    if (!clean.empty()) system.push_back({{"text", text}});
  };
  if (!req.system_prompt.empty()) pushSystem(req.system_prompt);
  nlohmann::json messages = nlohmann::json::array();
  auto appendMessage = [&](const std::string& role, nlohmann::json blocks) {
    if (blocks.empty()) return;
    if (!messages.empty() && messages.back().value("role", std::string{}) == role) {
      for (auto& block : blocks) messages.back()["content"].push_back(std::move(block));
    } else {
      messages.push_back({{"role", role}, {"content", std::move(blocks)}});
    }
  };
  for (size_t i = 0; i < transformed.messages.size(); ++i) {
    const auto& m = transformed.messages[i];
    if (m.role == Message::Role::System) {
      pushSystem(joinMessageText(m));
    } else if (m.role == Message::Role::User || m.role == Message::Role::Developer) {
      nlohmann::json blocks = nlohmann::json::array();
      for (const auto& b : m.content) {
        if (b.type == ContentBlock::Type::Text && !trimCopy(b.text).empty()) blocks.push_back({{"text", b.text}});
        else if (b.type == ContentBlock::Type::Image && !b.text.empty()) blocks.push_back(bedrockImageBlock(b));
      }
      if (blocks.empty()) blocks.push_back({{"text", "<empty>"}});
      appendMessage("user", std::move(blocks));
    } else if (m.role == Message::Role::Assistant) {
      nlohmann::json blocks = nlohmann::json::array();
      for (const auto& b : m.content) {
        if (b.type == ContentBlock::Type::Text) {
          if (!trimCopy(b.text).empty()) blocks.push_back({{"text", b.text}});
        } else if (b.type == ContentBlock::Type::ToolCall) {
          blocks.push_back({{"toolUse", {{"toolUseId", normId(b.tool_call_id)}, {"name", b.tool_name},
                                           {"input", parseArgsObject(b.tool_arguments)}}}});
        } else if (b.type == ContentBlock::Type::Reasoning) {
          const std::string thinking = b.text;
          if (b.reasoning_redacted) {
            // 不透明加密推理必须原样以 redactedContent 回放，不能降级成 reasoningText/signature。
            if (!b.signature.empty())
              blocks.push_back({{"reasoningContent", {{"redactedContent", b.signature}}}});
            continue;
          }
          if (trimCopy(thinking).empty() && b.signature.empty()) continue;
          if (claude) {
            if (b.signature.empty()) {
              blocks.push_back({{"text", thinking}});
            } else {
              blocks.push_back({{"reasoningContent", {{"reasoningText", {{"text", thinking}, {"signature", b.signature}}}}}});
            }
          } else {
            nlohmann::json rt = {{"text", thinking}};
            blocks.push_back({{"reasoningContent", {{"reasoningText", std::move(rt)}}}});
          }
        }
      }
      if (blocks.empty()) continue;
      appendMessage("assistant", std::move(blocks));
    } else if (m.role == Message::Role::Tool) {
      nlohmann::json results = nlohmann::json::array();
      size_t j = i;
      for (; j < transformed.messages.size() && transformed.messages[j].role == Message::Role::Tool; ++j) {
        const auto& tm = transformed.messages[j];
        nlohmann::json content = nlohmann::json::array();
        for (const auto& b : tm.content) {
          if (b.type == ContentBlock::Type::Text && !trimCopy(b.text).empty()) content.push_back({{"text", b.text}});
          else if (b.type == ContentBlock::Type::Image && !b.text.empty()) content.push_back(bedrockImageBlock(b));
        }
        if (content.empty()) content.push_back({{"text", "<empty>"}});
        results.push_back({{"toolResult", {{"toolUseId", normId(tm.tool_call_id)}, {"content", std::move(content)},
                                          {"status", tm.is_error ? "error" : "success"}}}});
      }
      i = j - 1;
      appendMessage("user", std::move(results));
    }
  }
  if (caching) {
    nlohmann::json cache_point = {{"cachePoint", {{"type", "default"}}}};
    if (cache_retention == "long") cache_point["cachePoint"]["ttl"] = "1h";
    if (!system.empty()) system.push_back(cache_point);
    if (!messages.empty() && messages.back().value("role", std::string{}) == "user") {
      messages.back()["content"].push_back(cache_point);
    }
  }

  nlohmann::json body = nlohmann::json::object();
  body["messages"] = std::move(messages);
  if (!system.empty()) body["system"] = std::move(system);
  nlohmann::json inference = nlohmann::json::object();
  if (req.selection.max_tokens > 0) inference["maxTokens"] = req.selection.max_tokens;
  if (req.selection.temperature.has_value()) inference["temperature"] = *req.selection.temperature;
  if (!inference.empty()) body["inferenceConfig"] = std::move(inference);
  if (!req.tools.empty()) {
    nlohmann::json tools = nlohmann::json::array();
    for (const auto& t : req.tools) {
      tools.push_back({{"toolSpec", {{"name", t.name}, {"description", t.description},
                                      {"inputSchema", {{"json", t.input_schema}}}}}});
    }
    body["toolConfig"] = {{"tools", std::move(tools)}};
  }

  // 推理参数按 Bedrock 模型族分流：Claude 用 additionalModelRequestFields.thinking，GPT 用嵌套 reasoning.effort，其余为扁平 reasoning_effort。
  const std::string effort = reasoningEffort(reasoning);
  const bool thinking_on = reasoning.mode == ReasoningWireSpec::Mode::Enable;
  nlohmann::json extra = nlohmann::json::object();
  if (claude) {
    if (thinking_on && !effort.empty()) {
      if (supportsAdaptiveThinking(model_id, model_name)) {
        nlohmann::json thinking = {{"type", "adaptive"}, {"display", "summarized"}};
        extra["thinking"] = std::move(thinking);
        extra["output_config"] = {{"effort", effort}};
      } else {
        int64_t budget = 16384;
        if (effort == "minimal") budget = budgets.minimal.has_value() ? *budgets.minimal : 1024;
        else if (effort == "low") budget = budgets.low.has_value() ? *budgets.low : 2048;
        else if (effort == "medium") budget = budgets.medium.has_value() ? *budgets.medium : 8192;
        else if (effort == "high" || effort == "xhigh" || effort == "max") budget = budgets.high.has_value() ? *budgets.high : 16384;
        extra["thinking"] = {{"type", "enabled"}, {"budget_tokens", budget}, {"display", "summarized"}};
        extra["anthropic_beta"] = nlohmann::json::array({"interleaved-thinking-2025-05-14"});
      }
    }
  } else if (!effort.empty()) {
    const std::string lower = lowerCopy(effort);
    const bool gpt = containsInsensitive(model_id, "gpt-") || containsInsensitive(model_name, "gpt-");
    const bool gpt_oss = containsInsensitive(model_id, "gpt-oss") || containsInsensitive(model_name, "gpt-oss");
    if (gpt_oss) {
      std::string mapped = lower;
      if (mapped == "minimal" || mapped == "xhigh" || mapped == "max") mapped = mapped == "xhigh" || mapped == "max" ? "high" : "low";
      extra["reasoning_effort"] = mapped;
    } else if (gpt) {
      std::string mapped = lower == "minimal" ? "low" : lower;
      extra["reasoning"] = {{"effort", mapped}};
    } else {
      extra["reasoning_effort"] = effort;
    }
  }
  if (!extra.empty()) body["additionalModelRequestFields"] = std::move(extra);
  return body;
}

void handleBedrockSseEvent(const net::SseEvent& ev, const ChunkCallback& on_chunk, BedrockSseState& state) {
  const std::string data = trimCopy(ev.data);
  if (data.empty()) return;
  auto parsed = nlohmann::json::parse(data, nullptr, false);
  if (parsed.is_discarded() || !parsed.is_object()) return;
  const nlohmann::json& j = parsed;
  const int64_t ts = nowEpochMs();
  auto blockFor = [&](int wire_idx) {
    auto it = state.block_index.find(wire_idx);
    if (it != state.block_index.end()) return it->second;
    const int blk = state.next_block_idx++;
    state.block_index[wire_idx] = blk;
    return blk;
  };
  // Bedrock 流内异常事件可能还带 originalMessage/originalStatusCode，不能限制 payload 只有 message 一个字段。
  auto bedrockErrorCode = [](std::string_view type) -> std::string {
    if (type == "throttlingException") return "rate_limit_error";
    if (type == "serviceUnavailableException" || type == "internalServerException" ||
        type == "modelStreamErrorException") return "server_error";
    if (type == "validationException") return "invalid_request_error";
    return std::string(type);
  };
  if (!ev.event.empty() && j.contains("message") && j["message"].is_string()) {
    state.stream_error = classifySseStreamError(bedrockErrorCode(ev.event), j["message"].get<std::string>());
    return;
  }
  if (!ev.event.empty() && ev.event.size() > 9 && ev.event.compare(ev.event.size() - 9, 9, "Exception") == 0) {
    state.stream_error = classifySseStreamError(bedrockErrorCode(ev.event), "Bedrock " + ev.event);
    return;
  }
  // AWS EventStream 的二进制事件 payload 直接是成员内容（如 {"contentBlockIndex":0,"delta":{...}}），
  // 同时兼容 {"contentBlockDelta":{...}} 这种包装形状。
  std::string event = ev.event;
  const nlohmann::json* payload = &j;
  for (const char* key : {"contentBlockStart", "contentBlockDelta", "contentBlockStop", "messageStop", "metadata"}) {
    if (j.size() == 1 && j.contains(key) && j[key].is_object()) {
      payload = &j[key];
      if (event.empty() || event == "message") event = key;
      break;
    }
  }
  const nlohmann::json& e = *payload;
  for (const char* key : {"internalServerException", "modelStreamErrorException", "validationException",
                          "throttlingException", "serviceUnavailableException"}) {
    if (j.contains(key) && j[key].is_object()) {
      const auto& e = j[key];
      state.stream_error = classifySseStreamError(key, jsonStrOr(e, "message", std::string("Bedrock ") + key));
      return;
    }
  }
  if (event == "contentBlockStart") {
    const int wire_idx = jsonIntOr(e, "contentBlockIndex", 0);
    if (e.contains("start") && e["start"].is_object() && e["start"].contains("toolUse") && e["start"]["toolUse"].is_object()) {
      const auto& tu = e["start"]["toolUse"];
      const int blk = state.next_block_idx++;
      state.block_index[wire_idx] = blk;
      state.tool_args_emitted[wire_idx] = false;
      StreamChunk c;
      c.kind = StreamChunk::Kind::ToolCallStart;
      c.time_ms = ts;
      c.index = blk;
      c.call_id = jsonStrOr(tu, "toolUseId");
      c.tool_name = jsonStrOr(tu, "name");
      on_chunk(c);
    }
  } else if (event == "contentBlockDelta") {
    const int wire_idx = jsonIntOr(e, "contentBlockIndex", 0);
    if (!e.contains("delta") || !e["delta"].is_object()) return;
    const auto& delta = e["delta"];
    if (delta.contains("text") && delta["text"].is_string()) {
      const int blk = blockFor(wire_idx);
      StreamChunk c;
      c.kind = StreamChunk::Kind::TextDelta;
      c.time_ms = ts;
      c.index = blk;
      c.text = delta["text"].get<std::string>();
      if (!c.text.empty()) on_chunk(c);
    } else if (delta.contains("toolUse") && delta["toolUse"].is_object()) {
      const int blk = blockFor(wire_idx);
      const std::string input = jsonStrOr(delta["toolUse"], "input");
      if (!input.empty()) {
        state.tool_args_emitted[wire_idx] = true;
        StreamChunk c;
        c.kind = StreamChunk::Kind::ToolCallDelta;
        c.time_ms = ts;
        c.index = blk;
        c.text = input;
        on_chunk(c);
      }
    } else if (delta.contains("reasoningContent") && delta["reasoningContent"].is_object()) {
      const auto& rc = delta["reasoningContent"];
      const int blk = blockFor(wire_idx);
      const std::string text = jsonStrOr(rc, "text");
      if (!text.empty()) {
        StreamChunk c;
        c.kind = StreamChunk::Kind::ReasoningDelta;
        c.time_ms = ts;
        c.index = blk;
        c.text = text;
        on_chunk(c);
      }
      const std::string sig = jsonStrOr(rc, "signature");
      if (!sig.empty()) {
        StreamChunk c;
        c.kind = StreamChunk::Kind::ReasoningSignature;
        c.time_ms = ts;
        c.index = blk;
        c.text = sig;
        c.replace_signature = false;
        on_chunk(c);
      }
      if (rc.contains("redactedContent")) {
        std::string bytes;
        if (rc["redactedContent"].is_string()) {
          auto decoded = crypto::fromBase64(rc["redactedContent"].get<std::string>());
          if (decoded.has_value()) bytes.assign(reinterpret_cast<const char*>(decoded->data()), decoded->size());
        } else if (rc["redactedContent"].is_array()) {
          for (const auto& b : rc["redactedContent"]) if (b.is_number_integer()) bytes.push_back(static_cast<char>(b.get<int>()));
        }
        if (!bytes.empty()) {
          if (!state.redacted_emitted[wire_idx]) {
            state.redacted_emitted[wire_idx] = true;
            StreamChunk gap;
            gap.kind = StreamChunk::Kind::ReasoningDelta;
            gap.time_ms = ts;
            gap.index = blk;
            gap.text = "[Reasoning redacted]";
            on_chunk(gap);
          }
          state.redacted_bytes[wire_idx].append(bytes);
          StreamChunk sc;
          sc.kind = StreamChunk::Kind::ReasoningSignature;
          sc.time_ms = ts;
          sc.index = blk;
          sc.text = crypto::toBase64(std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(state.redacted_bytes[wire_idx].data()), state.redacted_bytes[wire_idx].size()));
          sc.replace_signature = true;
          sc.reasoning_redacted = true;
          on_chunk(sc);
        }
      }
    }
  } else if (event == "contentBlockStop") {
    const int wire_idx = jsonIntOr(e, "contentBlockIndex", 0);
    if (state.tool_args_emitted.count(wire_idx) && !state.tool_args_emitted[wire_idx]) {
      auto it = state.block_index.find(wire_idx);
      if (it != state.block_index.end()) {
        StreamChunk c;
        c.kind = StreamChunk::Kind::ToolCallDelta;
        c.time_ms = ts;
        c.index = it->second;
        c.text = "{}";
        on_chunk(c);
      }
      state.tool_args_emitted[wire_idx] = true;
    }
  } else if (event == "messageStop") {
    const std::string raw = jsonStrOr(e, "stopReason");
    std::string reason = raw;
    if (raw == "end_turn" || raw == "stop_sequence") reason = "stop";
    else if (raw == "max_tokens" || raw == "model_context_window_exceeded") reason = "length";
    else if (raw == "tool_use") reason = "tool_calls";
    StreamChunk c;
    c.kind = StreamChunk::Kind::FinishReason;
    c.time_ms = ts;
    c.finish_reason = reason;
    on_chunk(c);
  } else if (event == "metadata" && e.contains("usage") && e["usage"].is_object()) {
    const auto& u = e["usage"];
    TokenUsage tu;
    tu.input_tokens = jsonInt64Or(u, "inputTokens", 0);
    tu.output_tokens = jsonInt64Or(u, "outputTokens", 0);
    tu.cache_read_tokens = jsonInt64Or(u, "cacheReadInputTokens", 0);
    tu.cache_write_tokens = jsonInt64Or(u, "cacheWriteInputTokens", 0);
    tu.total_tokens = jsonInt64Or(u, "totalTokens", tu.input_tokens + tu.output_tokens);
    StreamChunk c;
    c.kind = StreamChunk::Kind::Usage;
    c.time_ms = ts;
    c.usage = tu;
    on_chunk(c);
  }
}

AwsEventStreamDecoder::AwsEventStreamDecoder(Callback cb) : cb_(std::move(cb)) {}

void AwsEventStreamDecoder::feed(std::string_view bytes) {
  if (error_) return;
  buffer_.append(bytes);
  auto read32 = [](const char* p) -> uint32_t {
    return (static_cast<uint32_t>(static_cast<unsigned char>(p[0])) << 24) |
           (static_cast<uint32_t>(static_cast<unsigned char>(p[1])) << 16) |
           (static_cast<uint32_t>(static_cast<unsigned char>(p[2])) << 8) |
           static_cast<uint32_t>(static_cast<unsigned char>(p[3]));
  };
  while (buffer_.size() >= 12) {
    const uint32_t total = read32(buffer_.data());
    const uint32_t headers_len = read32(buffer_.data() + 4);
    if (total < 16 || static_cast<uint64_t>(headers_len) + 16 > total) {
      error_ = Error::make(ErrorDomain::Llm, "AWS_EVENT_STREAM", "Malformed AWS EventStream frame header", true);
      buffer_.clear();
      return;
    }
    if (total > kMaxFrameBytes) {
      error_ = Error::make(ErrorDomain::Llm, "AWS_EVENT_STREAM", "AWS EventStream frame exceeds the size limit", false);
      buffer_.clear();
      return;
    }
    const uint32_t payload_len = total - 16 - headers_len;
    if (buffer_.size() < total) return;
    std::string event_type;
    std::string message_type;
    std::string exception_type;
    size_t pos = 12;
    const size_t headers_end = 12 + headers_len;
    while (pos < headers_end && pos < buffer_.size()) {
      const size_t name_len = static_cast<unsigned char>(buffer_[pos++]);
      if (pos + name_len + 1 > headers_end) break;
      const std::string name(buffer_, pos, name_len);
      pos += name_len;
      const unsigned char type = static_cast<unsigned char>(buffer_[pos++]);
      auto read_string = [&]() -> std::string {
        if (pos + 2 > headers_end) return {};
        const size_t len = (static_cast<unsigned char>(buffer_[pos]) << 8) |
                           static_cast<unsigned char>(buffer_[pos + 1]);
        pos += 2;
        if (pos + len > headers_end) return {};
        std::string value(buffer_, pos, len);
        pos += len;
        return value;
      };
      if (type == 7) {
        const std::string value = read_string();
        if (name == ":event-type") event_type = value;
        else if (name == ":message-type") message_type = value;
        else if (name == ":exception-type") exception_type = value;
      } else if (type == 0 || type == 1) {
        // bool 无负载
      } else if (type == 2) {
        pos += 1;
      } else if (type == 3) {
        pos += 2;
      } else if (type == 4) {
        pos += 4;
      } else if (type == 5) {
        pos += 8;
      } else if (type == 6) {
        if (pos + 2 <= headers_end) {
          const size_t len = (static_cast<unsigned char>(buffer_[pos]) << 8) | static_cast<unsigned char>(buffer_[pos + 1]);
          pos += 2 + len;
        }
      } else if (type == 8) {
        pos += 8;
      } else if (type == 9) {
        pos += 16;
      } else {
        break;
      }
      pos = std::min(pos, headers_end);
    }
    // 异常事件没有 :event-type，只有 :exception-type；把它作为事件名上报供错误分类与重试。
    if (event_type.empty() && message_type == "exception") event_type = exception_type;
    const std::string_view payload(buffer_.data() + headers_end, payload_len);
    if (cb_) cb_(event_type, message_type, payload);
    buffer_.erase(0, total);
  }
}

void AwsEventStreamDecoder::finish() {
  if (!error_ && !buffer_.empty()) {
    error_ = Error::make(ErrorDomain::Llm, "AWS_EVENT_STREAM", "AWS EventStream ended inside a frame", true);
  }
  buffer_.clear();
}

std::string awsEndpointEncode(std::string_view value) {
  static const char* hex = "0123456789ABCDEF";
  std::string out;
  for (unsigned char c : value) {
    if (std::isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') out.push_back(static_cast<char>(c));
    else { out.push_back('%'); out.push_back(hex[c >> 4]); out.push_back(hex[c & 15]); }
  }
  return out;
}

std::string bedrockArnRegion(std::string_view model_id) {
  if (!model_id.starts_with("arn:aws")) return {};
  const size_t pos = model_id.find(":bedrock:");
  if (pos == std::string_view::npos) return {};
  const size_t begin = pos + 9;
  const size_t end = model_id.find(':', begin);
  if (end == std::string_view::npos) return {};
  return std::string(model_id.substr(begin, end - begin));
}

std::string bedrockEndpointRegion(std::string_view url) {
  const size_t scheme = url.find("://");
  if (scheme == std::string_view::npos) return {};
  size_t begin = scheme + 3;
  size_t end = url.find_first_of("/?#", begin);
  if (end == std::string_view::npos) end = url.size();
  std::string host = lowerCopy(url.substr(begin, end - begin));
  const size_t colon = host.find(':');
  if (colon != std::string::npos) host.resize(colon);
  const std::string prefix = "bedrock-runtime.";
  if (!host.starts_with(prefix)) return {};
  const size_t dot = host.find('.', prefix.size());
  if (dot == std::string::npos) return {};
  return host.substr(prefix.size(), dot - prefix.size());
}

void signAwsBedrockRequest(net::HttpRequest& req, std::string_view access_key, std::string_view secret_key,
                           std::string_view session_token, std::string_view region) {
  const size_t scheme = req.url.find("://");
  if (scheme == std::string::npos) return;
  size_t host_begin = scheme + 3;
  size_t path_begin = req.url.find_first_of("/?#", host_begin);
  std::string host = req.url.substr(host_begin, (path_begin == std::string::npos ? req.url.size() : path_begin) - host_begin);
  std::string path = path_begin == std::string::npos ? "/" : req.url.substr(path_begin);
  std::string query;
  const size_t q = path.find('?');
  if (q != std::string::npos) { query = path.substr(q + 1); path.resize(q); }
  if (path.empty()) path = "/";
  const std::string host_lower = lowerCopy(host);
  const std::string rgn = !region.empty() ? std::string(region) : (std::string("us-east-1"));
  const auto now = std::chrono::system_clock::now();
  const std::time_t seconds = std::chrono::system_clock::to_time_t(now);
  std::tm tm{};
#ifdef _WIN32
  gmtime_s(&tm, &seconds);
#else
  gmtime_r(&seconds, &tm);
#endif
  char date[9]{};
  char amzdate[17]{};
  std::strftime(date, sizeof(date), "%Y%m%d", &tm);
  std::strftime(amzdate, sizeof(amzdate), "%Y%m%dT%H%M%SZ", &tm);
  const std::string payload_hash = crypto::sha256Hex(req.body);
  // SigV4 要求规范头按小写名称字典序排列。
  std::string canonical_headers = "content-type:application/json\nhost:" + host_lower + "\n" +
                                 "x-amz-content-sha256:" + payload_hash + "\n" +
                                 "x-amz-date:" + amzdate + "\n";
  std::string signed_headers = "content-type;host;x-amz-content-sha256;x-amz-date";
  if (!session_token.empty()) {
    canonical_headers += "x-amz-security-token:" + std::string(session_token) + "\n";
    signed_headers += ";x-amz-security-token";
  }
  const std::string canonical_request = "POST\n" + path + "\n" + query + "\n" + canonical_headers + "\n" +
                                       signed_headers + "\n" + payload_hash;
  const std::string scope = std::string(date) + "/" + rgn + "/bedrock/aws4_request";
  const std::string string_to_sign = "AWS4-HMAC-SHA256\n" + std::string(amzdate) + "\n" + scope + "\n" +
                                    crypto::sha256Hex(canonical_request);
  auto sign = [](const std::string& key, const std::string& message) {
    const auto digest = crypto::hmacSha256(key, message);
    return std::string(reinterpret_cast<const char*>(digest.data()), digest.size());
  };
  const std::string k_date = sign("AWS4" + std::string(secret_key), date);
  const std::string k_region = sign(k_date, rgn);
  const std::string k_service = sign(k_region, "bedrock");
  const std::string k_signing = sign(k_service, "aws4_request");
  const auto signature_digest = crypto::hmacSha256(k_signing, string_to_sign);
  const std::string signature = crypto::toHexLower(signature_digest);
  auto upsert = [&](std::string_view name, std::string value) {
    for (auto& [existing, existing_value] : req.headers) {
      if (eqAsciiIgnoreCase(existing, name)) { existing_value = std::move(value); return; }
    }
    req.headers.emplace_back(std::string(name), std::move(value));
  };
  upsert("Host", host);
  upsert("x-amz-date", amzdate);
  upsert("x-amz-content-sha256", payload_hash);
  if (!session_token.empty()) upsert("x-amz-security-token", std::string(session_token));
  upsert("Authorization", "AWS4-HMAC-SHA256 Credential=" + std::string(access_key) + "/" + scope +
                         ", SignedHeaders=" + signed_headers + ", Signature=" + signature);
}

}  // namespace dsh::llm::detail
