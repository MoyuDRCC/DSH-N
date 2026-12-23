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
#include "llm/extended_protocols_internal.h"

namespace dsh::llm::detail {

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

}  // namespace dsh::llm::detail
