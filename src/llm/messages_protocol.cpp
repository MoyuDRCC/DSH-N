#include "llm/protocol_wire.h"

#include "base/time_utils.h"
#include "llm/deepseek/image_normalizer.h"
#include "llm/replay_transform.h"

#include <algorithm>

namespace dsh::llm {

namespace detail {

nlohmann::json parseToolArgsOrEmpty(std::string_view raw) {
  if (raw.empty()) return nlohmann::json::object();
  try {
    auto j = nlohmann::json::parse(raw);
    if (j.is_object()) return j;
  } catch (...) {
  }
  return nlohmann::json::object();
}

void handleMessagesSseEvent(const net::SseEvent& ev,
                            const ChunkCallback& on_chunk,
                            TokenUsage& acc_usage,
                            std::optional<Error>& sse_error) {
  if (ev.data.empty() || ev.data == "[DONE]") return;
  try {
    nlohmann::json j = nlohmann::json::parse(ev.data);
    if (!j.is_object()) return;
    const std::string type = jsonStrOr(j, "type", ev.event);
    const int64_t ts = nowEpochMs();

    auto mergeUsage = [&](const nlohmann::json& uj) {
      if (!uj.is_object()) return;
      if (uj.contains("input_tokens") && uj["input_tokens"].is_number_integer()) {
        acc_usage.input_tokens = jsonInt64Or(uj, "input_tokens", acc_usage.input_tokens);
      }
      if (uj.contains("output_tokens") && uj["output_tokens"].is_number_integer()) {
        acc_usage.output_tokens = jsonInt64Or(uj, "output_tokens", acc_usage.output_tokens);
      }
      if (uj.contains("cache_read_input_tokens") && uj["cache_read_input_tokens"].is_number_integer()) {
        acc_usage.cache_read_tokens = jsonInt64Or(uj, "cache_read_input_tokens", acc_usage.cache_read_tokens);
      }
      if (uj.contains("cache_creation_input_tokens") && uj["cache_creation_input_tokens"].is_number_integer()) {
        acc_usage.cache_write_tokens = jsonInt64Or(uj, "cache_creation_input_tokens", acc_usage.cache_write_tokens);
      }
      // Anthropic 不提供 total_tokens：由四个互斥分量持续重算
      acc_usage.total_tokens = acc_usage.input_tokens + acc_usage.output_tokens + acc_usage.cache_read_tokens +
                               acc_usage.cache_write_tokens;
    };

    if (type == "error") {
      std::string msg = "LLM SSE error";
      std::string code;
      if (j.contains("error") && j["error"].is_object()) {
        msg = jsonStrOr(j["error"], "message", msg);
        code = jsonStrOr(j["error"], "type");
        if (code.empty()) code = jsonStrOr(j["error"], "code");
      }
      sse_error = classifySseStreamError(code, std::move(msg));
      return;
    }

    if (type == "message_start" && j.contains("message") && j["message"].is_object()) {
      const auto& msg = j["message"];
      if (msg.contains("usage")) {
        mergeUsage(msg["usage"]);
      }
    } else if (type == "content_block_start" && j.contains("content_block") && j["content_block"].is_object()) {
      const int idx = jsonIntOr(j, "index", 0);
      if (idx < 0 || idx > 4096) return;
      const auto& cb = j["content_block"];
      const std::string cbt = jsonStrOr(cb, "type");
      if (cbt == "tool_use") {
        StreamChunk c;
        c.kind = StreamChunk::Kind::ToolCallStart;
        c.time_ms = ts;
        c.index = idx;
        c.call_id = jsonStrOr(cb, "id");
        c.tool_name = jsonStrOr(cb, "name");
        on_chunk(c);
      } else if (cbt == "text") {
        const std::string init_text = jsonStrOr(cb, "text");
        if (!init_text.empty()) {
          StreamChunk c;
          c.kind = StreamChunk::Kind::TextDelta;
          c.time_ms = ts;
          c.index = idx;
          c.text = init_text;
          on_chunk(c);
        }
      } else if (cbt == "thinking") {
        const std::string init_thinking = jsonStrOr(cb, "thinking");
        if (!init_thinking.empty()) {
          StreamChunk c;
          c.kind = StreamChunk::Kind::ReasoningDelta;
          c.time_ms = ts;
          c.index = idx;
          c.text = init_thinking;
          on_chunk(c);
        }
        const std::string init_sig = jsonStrOr(cb, "signature");
        if (!init_sig.empty()) {
          StreamChunk c;
          c.kind = StreamChunk::Kind::ReasoningSignature;
          c.time_ms = ts;
          c.index = idx;
          c.text = init_sig;
          on_chunk(c);
        }
      }
    } else if (type == "content_block_delta" && j.contains("delta") && j["delta"].is_object()) {
      const int idx = jsonIntOr(j, "index", 0);
      if (idx < 0 || idx > 4096) return;
      const auto& d = j["delta"];
      const std::string dt = jsonStrOr(d, "type");
      if (dt == "text_delta" && d.contains("text") && d["text"].is_string()) {
        StreamChunk c;
        c.kind = StreamChunk::Kind::TextDelta;
        c.time_ms = ts;
        c.index = idx;
        c.text = d["text"].get<std::string>();
        on_chunk(c);
      } else if (dt == "thinking_delta" && d.contains("thinking") && d["thinking"].is_string()) {
        StreamChunk c;
        c.kind = StreamChunk::Kind::ReasoningDelta;
        c.time_ms = ts;
        c.index = idx;
        c.text = d["thinking"].get<std::string>();
        on_chunk(c);
      } else if (dt == "signature_delta" && d.contains("signature") && d["signature"].is_string()) {
        StreamChunk c;
        c.kind = StreamChunk::Kind::ReasoningSignature;
        c.time_ms = ts;
        c.index = idx;
        c.text = d["signature"].get<std::string>();
        on_chunk(c);
      } else if (dt == "input_json_delta" && d.contains("partial_json") && d["partial_json"].is_string()) {
        StreamChunk c;
        c.kind = StreamChunk::Kind::ToolCallDelta;
        c.time_ms = ts;
        c.index = idx;
        c.text = d["partial_json"].get<std::string>();
        on_chunk(c);
      }
    } else if (type == "message_delta") {
      if (j.contains("usage")) {
        mergeUsage(j["usage"]);
        StreamChunk u_chunk;
        u_chunk.kind = StreamChunk::Kind::Usage;
        u_chunk.time_ms = ts;
        u_chunk.usage = acc_usage;
        on_chunk(u_chunk);
      }
      if (j.contains("delta") && j["delta"].is_object()) {
        const auto& d = j["delta"];
        const std::string stop_reason = jsonStrOr(d, "stop_reason");
        if (!stop_reason.empty()) {
          if (stop_reason == "refusal") {
            std::string msg = "Model refused to fulfill the request";
            if (d.contains("stop_details") && d["stop_details"].is_object()) {
              const std::string expl = jsonStrOr(d["stop_details"], "explanation");
              if (!expl.empty()) msg += ": " + expl;
            }
            sse_error = Error::make(ErrorDomain::Llm, "CONTENT_REFUSED", std::move(msg), false);
          } else if (stop_reason == "schema_enforcement_failed") {
            // Claude 5.6+ 严格 schema 的终止原因：请求本身有效，可按 SERVER 重新发送。
            sse_error = Error::make(ErrorDomain::Llm, "SERVER",
                                    "Claude's output did not match a strict schema (schema_enforcement_failed); the request can be sent again",
                                    true);
          }
          StreamChunk c;
          c.kind = StreamChunk::Kind::FinishReason;
          c.time_ms = ts;
          c.finish_reason = stop_reason;
          on_chunk(c);
        }
      }
    }
  } catch (const nlohmann::json::exception&) {
    return;
  }
}

nlohmann::json serializeDeepSeekMessagesBodyEx(
    const GenerateRequest& req,
    const std::unordered_map<std::string, std::string>* file_ids,
    const MessagesWireOptions& wire_opts,
    bool* out_has_tool_changes) {
  if (out_has_tool_changes != nullptr) *out_has_tool_changes = false;

  const bool is_ds = wire_opts.is_deepseek_protocol;
  const bool inline_mid_system = is_ds && (wire_opts.system_prompt_update == "in-history");
  const bool allow_tool_addition =
      is_ds && (wire_opts.tool_update == "in-history" || wire_opts.tool_update == "addition-only");
  const bool allow_tool_removal = is_ds && (wire_opts.tool_update == "in-history");

  nlohmann::json wire_messages = nlohmann::json::array();
  std::string combined_system = req.system_prompt;
  std::vector<nlohmann::json> pending_system_updates;

  auto flushSystemUpdates = [&]() {
    if (pending_system_updates.empty()) return;
    if (!wire_messages.empty() && wire_messages.back()["role"] == "user") {
      for (auto& su : pending_system_updates) {
        wire_messages.push_back(std::move(su));
      }
    } else {
      for (const auto& su : pending_system_updates) {
        for (const auto& cb : su["content"]) {
          if (cb.value("type", std::string{}) == "text") {
            const std::string t = cb.value("text", std::string{});
            if (!t.empty()) {
              if (!combined_system.empty()) combined_system += "\n\n";
              combined_system += t;
            }
          }
        }
      }
    }
    pending_system_updates.clear();
  };

  auto appendImageBlock = [&](nlohmann::json& arr, const ContentBlock& b) {
    if (b.image_offloaded) {
      arr.push_back({{"type", "text"},
                     {"text", "[Image offloaded: " + (b.file_name.empty() ? b.image_hash : b.file_name) + "]"}});
      return;
    }
    if (file_ids != nullptr && !b.image_hash.empty()) {
      const std::string att_key = canonicalAttachmentId(b.image_hash);
      if (auto it = file_ids->find(att_key); it != file_ids->end() && !it->second.empty()) {
        const std::string label = b.file_name.empty() ? att_key : b.file_name;
        arr.push_back({{"type", "text"}, {"text", "[Image: " + label + "]"}});
        arr.push_back({
            {"type", "image"},
            {"source", {
                {"type", "file"},
                {"file_id", it->second},
            }},
        });
        return;
      }
    }
    if (!b.text.empty()) {
      arr.push_back({
          {"type", "image"},
          {"source", {
              {"type", "base64"},
              {"media_type", b.image_media_type.empty() ? "image/png" : b.image_media_type},
              {"data", b.text},
          }},
      });
    } else {
      arr.push_back({{"type", "text"}, {"text", "[Image attachment: " + b.image_hash + "]"}});
    }
  };

  const bool think_on = (wire_opts.reasoning.mode == ReasoningWireSpec::Mode::Enable);
  const auto target_proto = is_ds ? TargetProtocol::DeepSeekMessages : TargetProtocol::AnthropicMessages;
  const auto transformed = transformMessagesForTarget(req, target_proto, think_on);
  if (!is_ds && req.on_prefix_digest && !transformed.prefix_digest.empty()) {
    req.on_prefix_digest(transformed.prefix_digest);
  }

  for (const auto& msg : transformed.messages) {
    if (msg.role == Message::Role::System) {
      std::string sys_text;
      for (const auto& b : msg.content) {
        if (b.type == ContentBlock::Type::Text && !b.text.empty()) {
          if (!sys_text.empty()) sys_text += "\n\n";
          sys_text += b.text;
        }
      }
      if (sys_text.empty()) continue;
      // 仅首段系统提示写入顶层 system；中段系统更新依模型声明的 system_prompt_update 策略决定原位 system 或降级 <system-reminder>
      if (wire_messages.empty()) {
        if (!combined_system.empty()) combined_system += "\n\n";
        combined_system += sys_text;
      } else if (inline_mid_system) {
        pending_system_updates.push_back(
            {{"role", "system"}, {"content", nlohmann::json::array({{{"type", "text"}, {"text", std::move(sys_text)}}})}});
      } else {
        nlohmann::json rem_blk = {{"type", "text"}, {"text", "<system-reminder>\n" + sys_text + "\n</system-reminder>"}};
        if (wire_messages.back()["role"] == "user") {
          wire_messages.back()["content"].push_back(std::move(rem_blk));
        } else {
          wire_messages.push_back({{"role", "user"}, {"content", nlohmann::json::array({std::move(rem_blk)})}});
        }
      }
      continue;
    }

    if (msg.role == Message::Role::Developer && is_ds) {
      nlohmann::json dev_blocks = nlohmann::json::array();
      std::string fallback_dev_text;
      for (const auto& b : msg.content) {
        if (b.type == ContentBlock::Type::Text && !b.text.empty()) {
          if (inline_mid_system) {
            dev_blocks.push_back({{"type", "text"}, {"text", b.text}});
          } else {
            if (!fallback_dev_text.empty()) fallback_dev_text += "\n\n";
            fallback_dev_text += b.text;
          }
        } else if (b.type == ContentBlock::Type::ToolAddition && !b.tool_name.empty()) {
          if (allow_tool_addition) {
            if (out_has_tool_changes != nullptr) *out_has_tool_changes = true;
            dev_blocks.push_back({{"type", "tool_addition"}, {"tool", {{"type", "tool_reference"}, {"name", b.tool_name}}}});
          }
        } else if (b.type == ContentBlock::Type::ToolRemoval && !b.tool_name.empty()) {
          if (allow_tool_removal) {
            if (out_has_tool_changes != nullptr) *out_has_tool_changes = true;
            dev_blocks.push_back({{"type", "tool_removal"}, {"tool", {{"type", "tool_reference"}, {"name", b.tool_name}}}});
          }
        }
      }
      if (!dev_blocks.empty()) {
        pending_system_updates.push_back({{"role", "system"}, {"content", std::move(dev_blocks)}});
      }
      if (!fallback_dev_text.empty()) {
        if (wire_messages.empty()) {
          if (!combined_system.empty()) combined_system += "\n\n";
          combined_system += fallback_dev_text;
        } else {
          nlohmann::json rem_blk = {{"type", "text"},
                                    {"text", "<system-reminder>\n" + fallback_dev_text + "\n</system-reminder>"}};
          if (wire_messages.back()["role"] == "user") {
            wire_messages.back()["content"].push_back(std::move(rem_blk));
          } else {
            wire_messages.push_back({{"role", "user"}, {"content", nlohmann::json::array({std::move(rem_blk)})}});
          }
        }
      }
      continue;
    }

    nlohmann::json blocks = nlohmann::json::array();
    if (msg.role == Message::Role::Tool) {
      nlohmann::json inner = nlohmann::json::array();
      for (const auto& b : msg.content) {
        if (b.type == ContentBlock::Type::Text && !b.text.empty()) {
          inner.push_back({{"type", "text"}, {"text", b.text}});
        } else if (b.type == ContentBlock::Type::Image) {
          appendImageBlock(inner, b);
        }
      }
      nlohmann::json tr = {
          {"type", "tool_result"},
          {"tool_use_id", msg.tool_call_id},
          {"content", std::move(inner)},
      };
      if (msg.is_error) tr["is_error"] = true;
      blocks.push_back(std::move(tr));
    } else if (msg.role == Message::Role::Assistant) {
      for (const auto& b : msg.content) {
        if (b.type == ContentBlock::Type::Text && !b.text.empty()) {
          blocks.push_back({{"type", "text"}, {"text", b.text}});
        } else if (b.type == ContentBlock::Type::Reasoning) {
          nlohmann::json th = {{"type", "thinking"}, {"thinking", b.text}};
          if (!b.signature.empty()) th["signature"] = b.signature;
          blocks.push_back(std::move(th));
        } else if (b.type == ContentBlock::Type::ToolCall) {
          blocks.push_back({
              {"type", "tool_use"},
              {"id", b.tool_call_id},
              {"name", b.tool_name},
              {"input", detail::parseToolArgsOrEmpty(b.tool_arguments)},
          });
        }
      }
    } else {
      for (const auto& b : msg.content) {
        if (b.type == ContentBlock::Type::Text && !b.text.empty()) {
          blocks.push_back({{"type", "text"}, {"text", b.text}});
        } else if (b.type == ContentBlock::Type::Image) {
          appendImageBlock(blocks, b);
        } else if (b.type == ContentBlock::Type::File) {
          blocks.push_back({{"type", "text"}, {"text", fileHandleText(b, std::nullopt)}});
        }
      }
    }

    if (blocks.empty()) continue;
    if (msg.role == Message::Role::Assistant) {
      flushSystemUpdates();
    }
    const std::string wire_role = (msg.role == Message::Role::Assistant) ? "assistant" : "user";
    if (!wire_messages.empty() && wire_messages.back()["role"] == wire_role) {
      for (auto& blk : blocks) wire_messages.back()["content"].push_back(std::move(blk));
    } else {
      wire_messages.push_back({{"role", wire_role}, {"content", std::move(blocks)}});
    }
  }
  flushSystemUpdates();

  // 合并后的 user 消息内部须保证 tool_result 块位于普通文本块之前
  for (auto& wm : wire_messages) {
    if (wm.is_object() && wm.value("role", std::string{}) == "user" &&
        wm.contains("content") && wm["content"].is_array() && wm["content"].size() > 1) {
      std::stable_partition(wm["content"].begin(), wm["content"].end(), [](const nlohmann::json& blk) {
        return blk.is_object() && blk.value("type", std::string{}) == "tool_result";
      });
    }
  }

  nlohmann::json body = {
      {"model", req.selection.model},
      {"stream", true},
      {"max_tokens", req.selection.max_tokens},
      {"messages", std::move(wire_messages)},
  };
  if (wire_opts.reasoning.mode == ReasoningWireSpec::Mode::Enable ||
      wire_opts.reasoning.mode == ReasoningWireSpec::Mode::Disable) {
    body["thinking"] = {{"type", think_on ? "enabled" : "disabled"}};
  }
  if (think_on) {
    // DeepSeek Messages 优先取映射后 wire_effort，仅透传 low | high | max
    const auto& eff = !wire_opts.reasoning.wire_effort.empty()
                          ? wire_opts.reasoning.wire_effort
                          : wire_opts.reasoning.canonical_effort;
    if (eff == "low" || eff == "high" || eff == "max") {
      body["output_config"] = {{"effort", eff}};
    }
  }
  if (!combined_system.empty()) {
    body["system"] = combined_system;
  }
  if (req.selection.temperature.has_value()) {
    body["temperature"] = *req.selection.temperature;
  }
  if (!req.tools.empty()) {
    nlohmann::json tools = nlohmann::json::array();
    for (const auto& t : req.tools) {
      nlohmann::json tj = {
          {"name", t.name},
          {"description", t.description},
          {"input_schema", t.input_schema},
      };
      if (allow_tool_addition && t.defer_loading) {
        tj["defer_loading"] = true;
      }
      tools.push_back(std::move(tj));
    }
    body["tools"] = std::move(tools);
  }
  if (wire_opts.include_session_log && !req.deepseek_ext.is_compact &&
      req.deepseek_ext.session_log_payload.is_object() &&
      !body.contains("dsh_session_log")) {
    body["dsh_session_log"] = req.deepseek_ext.session_log_payload;
  }
  return body;
}

namespace {
// Claude Code 2.x 的规范工具名
constexpr std::string_view kClaudeCodeToolNames[] = {
    "Read",      "Write",          "Edit",        "Bash",      "Grep",   "Glob",
    "AskUserQuestion", "EnterPlanMode", "ExitPlanMode", "KillShell", "NotebookEdit", "Skill",
    "Task",      "TaskOutput",     "TodoWrite",   "WebFetch",  "WebSearch"};
std::string toClaudeCodeToolName(std::string_view name) {
  std::string lower(name);
  for (char& c : lower) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  for (auto cc : kClaudeCodeToolNames) {
    std::string cc_lower(cc);
    for (char& c : cc_lower) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    if (cc_lower == lower) return std::string(cc);
  }
  return std::string(name);
}
void applyClaudeCodeToolNames(nlohmann::json& body) {
  if (body.contains("tools") && body["tools"].is_array()) {
    for (auto& tool : body["tools"]) {
      if (tool.is_object() && tool.contains("name") && tool["name"].is_string()) {
        tool["name"] = toClaudeCodeToolName(tool["name"].get<std::string>());
      }
    }
  }
  if (body.contains("messages") && body["messages"].is_array()) {
    for (auto& msg : body["messages"]) {
      if (!msg.is_object() || !msg.contains("content") || !msg["content"].is_array()) continue;
      for (auto& blk : msg["content"]) {
        if (blk.is_object() && blk.contains("type") && blk["type"] == "tool_use" && blk.contains("name") &&
            blk["name"].is_string()) {
          blk["name"] = toClaudeCodeToolName(blk["name"].get<std::string>());
        }
      }
    }
  }
}
}  // namespace

nlohmann::json serializeAnthropicMessagesBodyEx(const GenerateRequest& req,
                                                const ReasoningWireSpec& reasoning,
                                                bool attach_default_cache_control,
                                                bool claude_code_tool_names) {
  MessagesWireOptions opts;
  opts.is_deepseek_protocol = false;
  opts.reasoning = reasoning;
  auto body = serializeDeepSeekMessagesBodyEx(req, nullptr, opts, nullptr);
  if (claude_code_tool_names) applyClaudeCodeToolNames(body);
  if (body.contains("output_config")) body.erase("output_config");
  if (body.contains("thinking") && body["thinking"].is_object() &&
      jsonStrOr(body["thinking"], "type") == "enabled") {
    const std::string& eff = !reasoning.wire_effort.empty() ? reasoning.wire_effort : reasoning.canonical_effort;
    int budget = 4096;
    if (eff == "low") budget = 2048;
    else if (eff == "high") budget = 8192;
    else if (eff == "xhigh" || eff == "max") budget = 16384;
    if (req.selection.max_tokens > 1024) {
      budget = std::min(budget, std::max(1024, req.selection.max_tokens - 1024));
    }
    body["thinking"]["budget_tokens"] = budget;
    // Anthropic 启用 thinking 时不允许同时携带 temperature
    body.erase("temperature");
  }
  // Anthropic Messages 要求回放的 thinking 块必须带有非空 signature，无签名块需过滤
  if (body.contains("messages") && body["messages"].is_array()) {
    nlohmann::json filtered = nlohmann::json::array();
    for (auto& msg : body["messages"]) {
      if (msg.is_object() && jsonStrOr(msg, "role") == "assistant" &&
          msg.contains("content") && msg["content"].is_array()) {
        nlohmann::json kept = nlohmann::json::array();
        for (auto& blk : msg["content"]) {
          if (blk.is_object() && jsonStrOr(blk, "type") == "thinking" &&
              jsonStrOr(blk, "signature").empty()) {
            continue;
          }
          kept.push_back(std::move(blk));
        }
        if (kept.empty()) continue;
        msg["content"] = std::move(kept);
      }
      // 丢弃空 assistant 消息后若出现相邻同角色消息，合并其 content 数组以保持角色交替
      if (!filtered.empty() && filtered.back().is_object() && msg.is_object() &&
          jsonStrOr(filtered.back(), "role") == jsonStrOr(msg, "role") &&
          filtered.back().contains("content") && filtered.back()["content"].is_array() &&
          msg.contains("content") && msg["content"].is_array()) {
        for (auto& blk : msg["content"]) {
          filtered.back()["content"].push_back(std::move(blk));
        }
        continue;
      }
      filtered.push_back(std::move(msg));
    }
    body["messages"] = std::move(filtered);
  }
  if (attach_default_cache_control) {
    const nlohmann::json ephemeral_cc = {{"type", "ephemeral"}};
    if (body.contains("system") && body["system"].is_string()) {
      const std::string sys_str = body["system"].get<std::string>();
      body["system"] = nlohmann::json::array({{
          {"type", "text"},
          {"text", sys_str},
          {"cache_control", ephemeral_cc},
      }});
    }
    // 在末尾工具定义与末尾 user/system 消息上打上 cache_control 断点，
    // 使工具列表与整个对话历史前缀都能命中服务端 KV Cache；cacheRetention:none 时整段跳过。
    if (body.contains("tools") && body["tools"].is_array() && !body["tools"].empty()) {
      auto& last_tool = body["tools"].back();
      if (last_tool.is_object()) {
        last_tool["cache_control"] = ephemeral_cc;
      }
    }
    if (body.contains("messages") && body["messages"].is_array() && !body["messages"].empty()) {
      auto& last_msg = body["messages"].back();
      const std::string role = last_msg.is_object() ? jsonStrOr(last_msg, "role") : std::string{};
      if ((role == "user" || role == "system") && last_msg.contains("content") &&
          last_msg["content"].is_array() && !last_msg["content"].empty()) {
        auto& last_blk = last_msg["content"].back();
        const std::string btype = last_blk.is_object() ? jsonStrOr(last_blk, "type") : std::string{};
        if (btype == "text" || btype == "image" || btype == "tool_result" ||
            btype == "tool_addition" || btype == "tool_removal") {
          last_blk["cache_control"] = ephemeral_cc;
        }
      }
    }
  }
  return body;
}

}  // namespace detail

nlohmann::json ProviderRegistry::serializeDeepSeekMessagesBody(const GenerateRequest& req) {
  detail::MessagesWireOptions opts;
  opts.is_deepseek_protocol = true;
  opts.reasoning = detail::makeLegacyReasoningSpec(req.selection.reasoning_effort, {}, true, true);
  if (req.selection.model == "deepseek-flash" || req.selection.model.empty()) {
    opts.system_prompt_update = "in-history";
    opts.tool_update = "addition-only";
  }
  return detail::serializeDeepSeekMessagesBodyEx(req, nullptr, opts, nullptr);
}

nlohmann::json ProviderRegistry::serializeAnthropicMessagesBody(
    const GenerateRequest& req, bool can_disable_reasoning) {
  return detail::serializeAnthropicMessagesBodyEx(
      req, detail::makeLegacyReasoningSpec(req.selection.reasoning_effort, {}, can_disable_reasoning));
}

}  // namespace dsh::llm
