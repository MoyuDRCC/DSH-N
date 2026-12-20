#include "llm/protocol_wire.h"

#include "base/time_utils.h"
#include "llm/replay_transform.h"

#include <algorithm>

namespace dsh::llm {

namespace detail {

void handleOpenAiCompletionsSseEvent(const net::SseEvent& ev,
                                     const ChunkCallback& on_chunk,
                                     int& text_block_idx,
                                     int& reasoning_block_idx,
                                     std::unordered_map<int, int>& tool_idx_map,
                                     int& next_block_idx,
                                     std::optional<Error>& sse_error) {
  if (ev.data.empty() || ev.data == "[DONE]") return;
  try {
    nlohmann::json j = nlohmann::json::parse(ev.data);
    if (!j.is_object()) return;
    const int64_t ts = nowEpochMs();

    if (j.contains("error") && j["error"].is_object()) {
      const auto& err = j["error"];
      std::string msg = jsonStrOr(err, "message", "OpenAI SSE stream error");
      std::string code = jsonStrOr(err, "code");
      if (code.empty()) code = jsonStrOr(err, "type");
      sse_error = classifySseStreamError(code, std::move(msg));
      return;
    }

    if (j.contains("usage") && j["usage"].is_object()) {
      const auto& uj = j["usage"];
      // 对齐原版 pi-ai parseChunkUsage：input_tokens 严格记录未命中缓存的输入 Token，避免与 cache_read 重复计费/误触发压缩
      const int64_t prompt_tokens = jsonInt64Or(uj, "prompt_tokens", 0);
      int64_t cache_read = 0;
      int64_t cache_write = 0;
      if (uj.contains("prompt_tokens_details") && uj["prompt_tokens_details"].is_object()) {
        const auto& ptd = uj["prompt_tokens_details"];
        cache_read = jsonInt64Or(ptd, "cached_tokens", 0);
        cache_write = jsonInt64Or(ptd, "cache_write_tokens", 0);
      }
      if (cache_read == 0) {
        cache_read = jsonInt64Or(uj, "prompt_cache_hit_tokens", 0);
      }
      if (cache_read == 0) {
        cache_read = jsonInt64Or(uj, "cached_tokens", 0);
      }
      if (cache_write == 0) {
        cache_write = jsonInt64Or(uj, "prompt_cache_creation_tokens", 0);
      }
      TokenUsage u;
      u.input_tokens = std::max<int64_t>(0, prompt_tokens - cache_read - cache_write);
      u.output_tokens = jsonInt64Or(uj, "completion_tokens", 0);
      u.cache_read_tokens = cache_read;
      u.cache_write_tokens = cache_write;
      // pi-ai parseChunkUsage：totalTokens 为四个互斥分量之和（input + output + cacheRead + cacheWrite）
      u.total_tokens = u.input_tokens + u.output_tokens + cache_read + cache_write;
      if (uj.contains("completion_tokens_details") && uj["completion_tokens_details"].is_object()) {
        u.reasoning_tokens = jsonInt64Or(uj["completion_tokens_details"], "reasoning_tokens", 0);
      }
      StreamChunk c;
      c.kind = StreamChunk::Kind::Usage;
      c.time_ms = ts;
      c.usage = u;
      on_chunk(c);
    }

    if (!j.contains("choices") || !j["choices"].is_array() || j["choices"].empty()) return;
    const auto& ch = j["choices"][0];
    if (!ch.is_object()) return;
    if (ch.contains("delta") && ch["delta"].is_object()) {
      const auto& d = ch["delta"];
      std::string rc = jsonStrOr(d, "reasoning_content");
      if (rc.empty()) rc = jsonStrOr(d, "reasoning");
      if (!rc.empty()) {
        if (reasoning_block_idx < 0) reasoning_block_idx = next_block_idx++;
        StreamChunk c;
        c.kind = StreamChunk::Kind::ReasoningDelta;
        c.time_ms = ts;
        c.index = reasoning_block_idx;
        c.text = std::move(rc);
        on_chunk(c);
      }
      const std::string txt = jsonStrOr(d, "content");
      if (!txt.empty()) {
        if (text_block_idx < 0) text_block_idx = next_block_idx++;
        StreamChunk c;
        c.kind = StreamChunk::Kind::TextDelta;
        c.time_ms = ts;
        c.index = text_block_idx;
        c.text = txt;
        on_chunk(c);
      }
      if (d.contains("tool_calls") && d["tool_calls"].is_array()) {
        for (const auto& tc : d["tool_calls"]) {
          if (!tc.is_object()) continue;
          const int wire_idx = jsonIntOr(tc, "index", 0);
          auto it = tool_idx_map.find(wire_idx);
          const bool is_new = (it == tool_idx_map.end());
          const int blk_idx = is_new ? (tool_idx_map[wire_idx] = next_block_idx++) : it->second;

          const std::string cid = jsonStrOr(tc, "id");
          std::string fname;
          std::string fargs;
          if (tc.contains("function") && tc["function"].is_object()) {
            fname = jsonStrOr(tc["function"], "name");
            fargs = jsonStrOr(tc["function"], "arguments");
          }
          if (is_new || !cid.empty() || !fname.empty()) {
            StreamChunk sc;
            sc.kind = StreamChunk::Kind::ToolCallStart;
            sc.time_ms = ts;
            sc.index = blk_idx;
            sc.call_id = cid;
            sc.tool_name = fname;
            on_chunk(sc);
          }
          if (!fargs.empty()) {
            StreamChunk dc;
            dc.kind = StreamChunk::Kind::ToolCallDelta;
            dc.time_ms = ts;
            dc.index = blk_idx;
            dc.call_id = cid;
            dc.tool_name = fname;
            dc.text = fargs;
            on_chunk(dc);
          }
        }
      }
    }
    const std::string finish_reason = jsonStrOr(ch, "finish_reason");
    if (!finish_reason.empty()) {
      StreamChunk c;
      c.kind = StreamChunk::Kind::FinishReason;
      c.time_ms = ts;
      c.finish_reason = finish_reason;
      on_chunk(c);
    }
  } catch (const nlohmann::json::exception&) {
    return;
  }
}

nlohmann::json serializeOpenAiCompletionsBodyEx(
    const GenerateRequest& req,
    const ReasoningWireSpec& reasoning,
    const OpenAiWireOptions& wire_opts) {
  const auto transformed = transformMessagesForTarget(req, TargetProtocol::OpenAiCompletions);
  nlohmann::json msgs = nlohmann::json::array();
  if (!req.system_prompt.empty()) {
    msgs.push_back({{"role", "system"}, {"content", req.system_prompt}});
  }

  // 收集当前连续 tool 消息段中附带的图像块，待连续段结束后统一作为紧邻 user 多模态消息注入（遵守 OpenAI tool 序列规范）
  std::vector<ContentBlock> pending_tool_images;
  auto flushPendingToolImages = [&]() {
    if (pending_tool_images.empty()) return;
    nlohmann::json parts = nlohmann::json::array();
    parts.push_back({{"type", "text"}, {"text", "[Tool visual output attached]"}});
    for (const auto& img : pending_tool_images) {
      if (!img.text.empty()) {
        const std::string mime = img.image_media_type.empty() ? "image/png" : img.image_media_type;
        parts.push_back({
            {"type", "image_url"},
            {"image_url", {{"url", "data:" + mime + ";base64," + img.text}}},
        });
      }
    }
    pending_tool_images.clear();
    if (parts.size() > 1) {
      msgs.push_back({{"role", "user"}, {"content", std::move(parts)}});
    }
  };

  bool seen_non_system = false;
  bool has_tool_history = false;
  for (const auto& m : transformed.messages) {
    if (m.role != Message::Role::Tool) {
      flushPendingToolImages();
    }
    if (m.role == Message::Role::System) {
      std::string s;
      for (const auto& b : m.content) {
        if (b.type == ContentBlock::Type::Text && !b.text.empty()) {
          if (!s.empty()) s += "\n\n";
          s += b.text;
        }
      }
      if (!s.empty()) {
        // 对齐原版 pi-ai context.ts：仅首段系统消息发 role="system"，对话中段系统更新降级为 <system-reminder> user 消息以保护前缀 KV Cache
        if (!seen_non_system) {
          msgs.push_back({{"role", "system"}, {"content", std::move(s)}});
        } else {
          msgs.push_back({{"role", "user"}, {"content", "<system-reminder>\n" + s + "\n</system-reminder>"}});
        }
      }
    } else if (m.role == Message::Role::Tool) {
      seen_non_system = true;
      has_tool_history = true;
      std::string txt;
      for (const auto& b : m.content) {
        if (b.type == ContentBlock::Type::Text) {
          txt += b.text;
        } else if (b.type == ContentBlock::Type::Image) {
          if (b.image_offloaded) {
            if (!txt.empty()) txt += "\n";
            txt += "[Image offloaded: " + (b.file_name.empty() ? b.image_hash : b.file_name) + "]";
          } else {
            pending_tool_images.push_back(b);
          }
        }
      }
      if (txt.empty() && pending_tool_images.empty()) {
        txt = "(no output)";
      }
      msgs.push_back({
          {"role", "tool"},
          {"tool_call_id", m.tool_call_id},
          {"content", txt},
      });
    } else if (m.role == Message::Role::Assistant) {
      seen_non_system = true;
      std::string txt;
      std::string reasoning_txt;
      nlohmann::json tool_calls = nlohmann::json::array();
      for (const auto& b : m.content) {
        if (b.type == ContentBlock::Type::Text) txt += b.text;
        else if (b.type == ContentBlock::Type::Reasoning) reasoning_txt += b.text;
        else if (b.type == ContentBlock::Type::ToolCall) {
          tool_calls.push_back({
              {"id", b.tool_call_id},
              {"type", "function"},
              {"function", {{"name", b.tool_name}, {"arguments", b.tool_arguments.empty() ? "{}" : b.tool_arguments}}},
          });
        }
      }
      // 对齐原版 pi-ai requiresNonNullAssistantContent：纯 tool_calls 且无文本时默认发 null，显式开启才发 ""
      nlohmann::json am = {{"role", "assistant"}};
      if (txt.empty() && !tool_calls.empty() && !wire_opts.requires_non_null_assistant_content) {
        am["content"] = nullptr;
      } else {
        am["content"] = txt;
      }
      if (!reasoning_txt.empty() && wire_opts.supports_reasoning_content) am["reasoning_content"] = reasoning_txt;
      if (!tool_calls.empty()) {
        has_tool_history = true;
        am["tool_calls"] = std::move(tool_calls);
      }
      msgs.push_back(std::move(am));
    } else {
      seen_non_system = true;
      bool has_img = false;
      for (const auto& b : m.content) {
        if (b.type == ContentBlock::Type::Image && !b.image_offloaded && !b.text.empty()) {
          has_img = true;
          break;
        }
      }
      if (!has_img) {
        std::string txt;
        for (const auto& b : m.content) {
          if (b.type == ContentBlock::Type::Text) {
            txt += b.text;
          } else if (b.type == ContentBlock::Type::Image && b.image_offloaded) {
            if (!txt.empty()) txt += "\n";
            txt += "[Image offloaded: " + (b.file_name.empty() ? b.image_hash : b.file_name) + "]";
          } else if (b.type == ContentBlock::Type::File) {
            if (!txt.empty()) txt += "\n";
            txt += fileHandleText(b, std::nullopt);
          }
        }
        // 跳过空内容 user 消息（如原地续跑的 retry 标记），与 Messages 协议及原版保持一致
        if (!txt.empty()) {
          msgs.push_back({{"role", "user"}, {"content", txt}});
        }
      } else {
        nlohmann::json parts = nlohmann::json::array();
        for (const auto& b : m.content) {
          if (b.type == ContentBlock::Type::Text && !b.text.empty()) {
            parts.push_back({{"type", "text"}, {"text", b.text}});
          } else if (b.type == ContentBlock::Type::Image) {
            if (b.image_offloaded) {
              parts.push_back({{"type", "text"},
                               {"text", "[Image offloaded: " + (b.file_name.empty() ? b.image_hash : b.file_name) + "]"}});
            } else if (!b.text.empty()) {
              const std::string mime = b.image_media_type.empty() ? "image/png" : b.image_media_type;
              parts.push_back({
                  {"type", "image_url"},
                  {"image_url", {{"url", "data:" + mime + ";base64," + b.text}}},
              });
            }
          } else if (b.type == ContentBlock::Type::File) {
            parts.push_back({{"type", "text"}, {"text", fileHandleText(b, std::nullopt)}});
          }
        }
        msgs.push_back({{"role", "user"}, {"content", std::move(parts)}});
      }
    }
  }
  flushPendingToolImages();

  nlohmann::json body = {
      {"model", req.selection.model},
      {"stream", true},
      {"stream_options", {{"include_usage", true}}},
      {wire_opts.use_max_completion_tokens ? "max_completion_tokens" : "max_tokens", req.selection.max_tokens},
      {"messages", std::move(msgs)},
  };
  // 对齐原版 pi-ai openai-completions.js：按统一 ReasoningWireSpec 与路由 thinking_format 映射思考字段
  const bool think_on = (reasoning.mode == ReasoningWireSpec::Mode::Enable);
  const bool think_off = (reasoning.mode == ReasoningWireSpec::Mode::Disable);
  if (wire_opts.thinking_format == "deepseek" || wire_opts.thinking_format == "zai") {
    if (think_on || think_off) {
      body["thinking"] = {{"type", think_on ? "enabled" : "disabled"}};
    }
  } else if (wire_opts.thinking_format == "qwen") {
    if (think_on || think_off) {
      body["enable_thinking"] = think_on;
    }
  } else if (wire_opts.thinking_format == "qwen-chat-template") {
    if (think_on || think_off) {
      body["chat_template_kwargs"] = {{"enable_thinking", think_on}};
    }
  } else if (wire_opts.thinking_format == "openrouter") {
    if (think_on) {
      const std::string& eff = !reasoning.wire_effort.empty() ? reasoning.wire_effort : reasoning.canonical_effort;
      if (!eff.empty()) body["reasoning"] = {{"effort", eff}};
    } else if (think_off) {
      if (!reasoning.wire_effort.empty()) {
        body["reasoning"] = {{"effort", reasoning.wire_effort}};
      } else {
        body["reasoning"] = {{"enabled", false}};
      }
    }
  } else if ((think_on || think_off) && !reasoning.wire_effort.empty()) {
    body["reasoning_effort"] = reasoning.wire_effort;
  }
  if (req.selection.temperature.has_value()) {
    body["temperature"] = *req.selection.temperature;
  }
  if (!req.tools.empty()) {
    nlohmann::json tools = nlohmann::json::array();
    for (const auto& t : req.tools) {
      tools.push_back({
          {"type", "function"},
          {"function", {
              {"name", t.name},
              {"description", t.description},
              {"parameters", t.input_schema},
          }},
      });
    }
    body["tools"] = std::move(tools);
  } else if (has_tool_history && wire_opts.requires_tools_with_tool_history) {
    // 对齐原版 pi-ai requiresToolsWithToolHistory：历史含工具调用而本步无工具时显式发空 tools 数组
    body["tools"] = nlohmann::json::array();
  }
  return body;
}

nlohmann::json serializeOpenAiResponsesBodyEx(
    const GenerateRequest& req,
    const ReasoningWireSpec& reasoning,
    const OpenAiWireOptions& wire_opts) {
  const auto transformed = transformMessagesForTarget(req, TargetProtocol::OpenAiResponses);
  std::string instructions = req.system_prompt;
  nlohmann::json input = nlohmann::json::array();

  std::vector<ContentBlock> pending_resp_images;
  auto flushRespToolImages = [&]() {
    if (pending_resp_images.empty()) return;
    nlohmann::json content = nlohmann::json::array({{{"type", "input_text"}, {"text", "[Tool visual output attached]"}}});
    for (const auto& img : pending_resp_images) {
      if (!img.text.empty()) {
        const std::string mime = img.image_media_type.empty() ? "image/png" : img.image_media_type;
        content.push_back({{"type", "input_image"}, {"image_url", "data:" + mime + ";base64," + img.text}});
      }
    }
    pending_resp_images.clear();
    if (content.size() > 1) {
      input.push_back({{"type", "message"}, {"role", "user"}, {"content", std::move(content)}});
    }
  };

  for (const auto& m : transformed.messages) {
    if (m.role != Message::Role::Tool) {
      flushRespToolImages();
    }
    if (m.role == Message::Role::System) {
      std::string s;
      for (const auto& b : m.content) {
        if (b.type == ContentBlock::Type::Text && !b.text.empty()) {
          if (!s.empty()) s += "\n\n";
          s += b.text;
        }
      }
      if (!s.empty()) {
        // 仅首段系统提示写入 instructions；中段系统更新追加为 user 侧提醒，防止改写 instructions 击穿前缀缓存
        if (input.empty()) {
          if (!instructions.empty()) instructions += "\n\n";
          instructions += s;
        } else {
          input.push_back({
              {"type", "message"},
              {"role", "user"},
              {"content", nlohmann::json::array({{{"type", "input_text"},
                                                  {"text", "<system-reminder>\n" + s + "\n</system-reminder>"}}})},
          });
        }
      }
    } else if (m.role == Message::Role::Tool) {
      std::string txt;
      for (const auto& b : m.content) {
        if (b.type == ContentBlock::Type::Text) txt += b.text;
        else if (b.type == ContentBlock::Type::Image) pending_resp_images.push_back(b);
      }
      input.push_back({
          {"type", "function_call_output"},
          {"call_id", m.tool_call_id},
          {"output", txt},
      });
    } else if (m.role == Message::Role::Assistant) {
      // 回放同模型加密推理项以保持 Responses API 多步推理连贯与前缀缓存复用
      for (const auto& b : m.content) {
        if (b.type == ContentBlock::Type::Reasoning && !b.signature.empty()) {
          nlohmann::json item = {{"type", "reasoning"}, {"summary", nlohmann::json::array()}};
          if (!b.text.empty()) {
            item["summary"].push_back({{"type", "summary_text"}, {"text", b.text}});
          }
          auto parsed = nlohmann::json::parse(b.signature, nullptr, false);
          if (parsed.is_object() && parsed.contains("encrypted_content")) {
            item["encrypted_content"] = parsed["encrypted_content"];
            const std::string rid = jsonStrOr(parsed, "id");
            if (!rid.empty()) item["id"] = rid;
          } else {
            item["encrypted_content"] = b.signature;
          }
          input.push_back(std::move(item));
        }
      }
      std::string txt;
      for (const auto& b : m.content) {
        if (b.type == ContentBlock::Type::Text && !b.text.empty()) {
          txt += b.text;
        }
      }
      if (!txt.empty()) {
        input.push_back({
            {"type", "message"},
            {"role", "assistant"},
            {"content", nlohmann::json::array({{{"type", "output_text"}, {"text", txt}}})},
        });
      }
      for (const auto& b : m.content) {
        if (b.type == ContentBlock::Type::ToolCall) {
          input.push_back({
              {"type", "function_call"},
              {"call_id", b.tool_call_id},
              {"name", b.tool_name},
              {"arguments", b.tool_arguments.empty() ? "{}" : b.tool_arguments},
          });
        }
      }
    } else {
      nlohmann::json content = nlohmann::json::array();
      for (const auto& b : m.content) {
        if (b.type == ContentBlock::Type::Text && !b.text.empty()) {
          content.push_back({{"type", "input_text"}, {"text", b.text}});
        } else if (b.type == ContentBlock::Type::Image && !b.text.empty()) {
          const std::string mime = b.image_media_type.empty() ? "image/png" : b.image_media_type;
          content.push_back({{"type", "input_image"}, {"image_url", "data:" + mime + ";base64," + b.text}});
        } else if (b.type == ContentBlock::Type::File) {
          content.push_back({{"type", "input_text"}, {"text", fileHandleText(b, std::nullopt)}});
        }
      }
      if (content.empty()) {
        continue;
      }
      input.push_back({
          {"type", "message"},
          {"role", "user"},
          {"content", std::move(content)},
      });
    }
  }
  flushRespToolImages();

  nlohmann::json body = {
      {"model", req.selection.model},
      {"stream", true},
      {"store", false},
      {"input", std::move(input)},
  };
  if (wire_opts.prompt_cache_key_mode != "disabled" && !req.deepseek_ext.session_id.empty()) {
    // 对齐原版 pi-ai openai-responses.js：默认/enabled 下发 prompt_cache_key（上限 64 字符），disabled 时显式关闭
    std::string cache_key = req.deepseek_ext.session_id;
    if (cache_key.size() > 64) cache_key.resize(64);
    body["prompt_cache_key"] = std::move(cache_key);
  }
  if (req.selection.max_tokens > 0) {
    body["max_output_tokens"] = req.selection.max_tokens;
  }
  if (!instructions.empty()) {
    body["instructions"] = instructions;
  }
  if (reasoning.mode == ReasoningWireSpec::Mode::Enable) {
    const std::string& eff = !reasoning.wire_effort.empty() ? reasoning.wire_effort : reasoning.canonical_effort;
    if (!eff.empty()) {
      body["reasoning"] = {{"effort", eff}};
      if (!eqAsciiIgnoreCase(eff, "none")) {
        body["include"] = nlohmann::json::array({"reasoning.encrypted_content"});
      }
    }
  } else if (reasoning.mode == ReasoningWireSpec::Mode::Disable) {
    // off 档位未填自定义 wire 值时，按上游 Responses 规范默认下发 effort="none"
    const std::string& eff = !reasoning.wire_effort.empty() ? reasoning.wire_effort : std::string{"none"};
    body["reasoning"] = {{"effort", eff}};
  }
  if (req.selection.temperature.has_value()) {
    body["temperature"] = *req.selection.temperature;
  }
  if (!req.tools.empty()) {
    nlohmann::json tools = nlohmann::json::array();
    for (const auto& t : req.tools) {
      tools.push_back({
          {"type", "function"},
          {"name", t.name},
          {"description", t.description},
          {"parameters", t.input_schema},
      });
    }
    body["tools"] = std::move(tools);
  }
  return body;
}

}  // namespace detail

nlohmann::json ProviderRegistry::serializeOpenAiCompletionsBody(
    const GenerateRequest& req,
    std::string_view wire_reasoning_effort,
    const OpenAiWireOptions& wire_opts) {
  return detail::serializeOpenAiCompletionsBodyEx(
      req, detail::makeLegacyReasoningSpec(req.selection.reasoning_effort, wire_reasoning_effort,
                                           wire_opts.can_disable_reasoning,
                                           detail::isBooleanThinkingFormat(wire_opts.thinking_format)),
      wire_opts);
}

nlohmann::json ProviderRegistry::serializeOpenAiResponsesBody(
    const GenerateRequest& req,
    std::string_view wire_reasoning_effort,
    const OpenAiWireOptions& wire_opts) {
  return detail::serializeOpenAiResponsesBodyEx(
      req, detail::makeLegacyReasoningSpec(req.selection.reasoning_effort, wire_reasoning_effort,
                                           wire_opts.can_disable_reasoning),
      wire_opts);
}

void ProviderRegistry::parseOpenAiResponsesSseEvent(const net::SseEvent& ev,
                                                    const ChunkCallback& on_chunk,
                                                    OpenAiResponsesSseState& state) {
  if (ev.data.empty() || ev.data == "[DONE]") return;
  try {
    nlohmann::json j = nlohmann::json::parse(ev.data);
    if (!j.is_object()) return;
    const std::string type = jsonStrOr(j, "type", ev.event);
    const int64_t ts = nowEpochMs();

    if (type == "response.output_text.delta") {
      const std::string delta = jsonStrOr(j, "delta");
      if (!delta.empty()) {
        if (state.text_block_idx < 0) state.text_block_idx = state.next_block_idx++;
        StreamChunk c;
        c.kind = StreamChunk::Kind::TextDelta;
        c.time_ms = ts;
        c.index = state.text_block_idx;
        c.text = delta;
        on_chunk(c);
      }
    } else if (type == "response.reasoning_summary_text.delta" ||
               type == "response.reasoning_text.delta") {
      const std::string delta = jsonStrOr(j, "delta");
      if (!delta.empty()) {
        if (state.reasoning_block_idx < 0) state.reasoning_block_idx = state.next_block_idx++;
        StreamChunk c;
        c.kind = StreamChunk::Kind::ReasoningDelta;
        c.time_ms = ts;
        c.index = state.reasoning_block_idx;
        c.text = delta;
        on_chunk(c);
      }
    } else if (type == "response.output_item.added" && j.contains("item") && j["item"].is_object()) {
      const auto& item = j["item"];
      const std::string item_type = jsonStrOr(item, "type");
      if (item_type == "function_call") {
        state.saw_tool_call = true;
        const int out_idx = jsonIntOr(j, "output_index", -1);
        const std::string item_id = jsonStrOr(item, "id");
        std::string call_id = jsonStrOr(item, "call_id");
        if (call_id.empty()) call_id = item_id;
        const std::string fname = jsonStrOr(item, "name");

        const int blk_idx = state.next_block_idx++;
        if (out_idx >= 0) state.output_idx_to_block[out_idx] = blk_idx;
        if (!item_id.empty()) state.item_id_to_block[item_id] = blk_idx;

        StreamChunk sc;
        sc.kind = StreamChunk::Kind::ToolCallStart;
        sc.time_ms = ts;
        sc.index = blk_idx;
        sc.call_id = call_id;
        sc.tool_name = fname;
        on_chunk(sc);
      }
    } else if (type == "response.function_call_arguments.delta") {
      const std::string delta = jsonStrOr(j, "delta");
      if (!delta.empty()) {
        int blk_idx = -1;
        const std::string item_id = jsonStrOr(j, "item_id");
        if (!item_id.empty()) {
          auto it = state.item_id_to_block.find(item_id);
          if (it != state.item_id_to_block.end()) blk_idx = it->second;
        }
        if (blk_idx < 0) {
          const int out_idx = jsonIntOr(j, "output_index", -1);
          if (out_idx >= 0) {
            auto it = state.output_idx_to_block.find(out_idx);
            if (it != state.output_idx_to_block.end()) blk_idx = it->second;
          }
        }
        if (blk_idx < 0) blk_idx = state.next_block_idx++;

        StreamChunk dc;
        dc.kind = StreamChunk::Kind::ToolCallDelta;
        dc.time_ms = ts;
        dc.index = blk_idx;
        dc.text = delta;
        on_chunk(dc);
      }
    } else if (type == "response.output_item.done" && j.contains("item") && j["item"].is_object()) {
      const auto& item = j["item"];
      if (jsonStrOr(item, "type") == "reasoning") {
        const std::string enc = jsonStrOr(item, "encrypted_content");
        if (!enc.empty()) {
          if (state.reasoning_block_idx < 0) state.reasoning_block_idx = state.next_block_idx++;
          nlohmann::json sig_obj = {{"encrypted_content", enc}};
          const std::string rid = jsonStrOr(item, "id");
          if (!rid.empty()) sig_obj["id"] = rid;
          StreamChunk sc;
          sc.kind = StreamChunk::Kind::ReasoningSignature;
          sc.time_ms = ts;
          sc.index = state.reasoning_block_idx;
          sc.text = sig_obj.dump();
          sc.replace_signature = true;
          on_chunk(sc);
        }
      }
    } else if (type == "response.completed" || type == "response.done" || type == "response.incomplete") {
      if (j.contains("response") && j["response"].is_object() &&
          j["response"].contains("usage") && j["response"]["usage"].is_object()) {
        const auto& u = j["response"]["usage"];
        // 对齐原版 pi-ai openai-responses-shared.js：input_tokens 已包含 cached_tokens 与 cache_write_tokens，需扣除
        const int64_t raw_input = jsonInt64Or(u, "input_tokens", 0);
        int64_t cache_read = 0;
        int64_t cache_write = 0;
        if (u.contains("input_tokens_details") && u["input_tokens_details"].is_object()) {
          cache_read = jsonInt64Or(u["input_tokens_details"], "cached_tokens", 0);
          cache_write = jsonInt64Or(u["input_tokens_details"], "cache_write_tokens", 0);
        }
        TokenUsage tu;
        tu.input_tokens = std::max<int64_t>(0, raw_input - cache_read - cache_write);
        tu.output_tokens = jsonInt64Or(u, "output_tokens", 0);
        tu.cache_read_tokens = cache_read;
        tu.cache_write_tokens = cache_write;
        // pi-ai openai-responses-shared：直接保留提供方聚合的 total_tokens（缺失记 0 视为未知）
        tu.total_tokens = jsonInt64Or(u, "total_tokens", 0);
        if (u.contains("output_tokens_details") && u["output_tokens_details"].is_object()) {
          tu.reasoning_tokens = jsonInt64Or(u["output_tokens_details"], "reasoning_tokens", 0);
        }
        StreamChunk uc;
        uc.kind = StreamChunk::Kind::Usage;
        uc.time_ms = ts;
        uc.usage = tu;
        on_chunk(uc);
      }
      StreamChunk fc;
      fc.kind = StreamChunk::Kind::FinishReason;
      fc.time_ms = ts;
      if (type == "response.incomplete") {
        // 将 Responses API 未完成原因映射为统一的 finish_reason
        std::string reason;
        if (j.contains("response") && j["response"].is_object() &&
            j["response"].contains("incomplete_details") &&
            j["response"]["incomplete_details"].is_object()) {
          reason = jsonStrOr(j["response"]["incomplete_details"], "reason");
        }
        if (reason == "max_output_tokens") {
          fc.finish_reason = "length";
        } else if (reason == "content_filter") {
          fc.finish_reason = "content_filter";
        } else {
          fc.finish_reason = "stop";
        }
      } else {
        fc.finish_reason = state.saw_tool_call ? "tool_calls" : "stop";
      }
      on_chunk(fc);
    } else if (type == "error" || type == "response.failed") {
      std::string msg = "OpenAI Responses SSE error";
      std::string code;
      if (j.contains("error") && j["error"].is_object()) {
        msg = jsonStrOr(j["error"], "message", msg);
        code = jsonStrOr(j["error"], "code");
        if (code.empty()) code = jsonStrOr(j["error"], "type");
      } else if (j.contains("response") && j["response"].is_object() &&
                 j["response"].contains("error") && j["response"]["error"].is_object()) {
        const auto& err = j["response"]["error"];
        msg = jsonStrOr(err, "message", msg);
        code = jsonStrOr(err, "code");
        if (code.empty()) code = jsonStrOr(err, "type");
      }
      state.stream_error = classifySseStreamError(code, std::move(msg));
    }
  } catch (const nlohmann::json::exception&) {
    return;
  }
}

}  // namespace dsh::llm
