#include "llm/protocol_wire.h"

#include "base/time_utils.h"
#include "llm/provider_internal.h"
#include "llm/replay_transform.h"

#include <algorithm>
#include <cctype>
#include <unordered_map>

namespace dsh::llm {

namespace {

// 将 JSON Schema 递归清洗为 Gemini functionDeclarations 可接受子集（去除 $schema 等元键）
nlohmann::json sanitizeGeminiSchema(const nlohmann::json& schema) {
  if (!schema.is_object()) return schema;
  nlohmann::json out = nlohmann::json::object();
  for (auto it = schema.begin(); it != schema.end(); ++it) {
    const std::string& k = it.key();
    if (k == "$schema" || k == "additionalProperties" || k == "$id" || k == "title") continue;
    if (it.value().is_object()) {
      out[k] = sanitizeGeminiSchema(it.value());
    } else if (it.value().is_array()) {
      nlohmann::json arr = nlohmann::json::array();
      for (const auto& elem : it.value()) {
        arr.push_back(elem.is_object() ? sanitizeGeminiSchema(elem) : elem);
      }
      out[k] = std::move(arr);
    } else {
      out[k] = it.value();
    }
  }
  return out;
}

// Gemini thinkingLevel 支持 MINIMAL / LOW / MEDIUM / HIGH / XHIGH
std::string toGeminiThinkingLevel(std::string_view effort) {
  std::string upper;
  upper.reserve(effort.size());
  for (unsigned char c : effort) upper.push_back(static_cast<char>(std::toupper(c)));
  if (upper == "MINIMAL" || upper == "LOW" || upper == "MEDIUM" || upper == "HIGH" || upper == "XHIGH") {
    return upper;
  }
  return {};
}

// Gemini 要求 functionCall/functionResponse 的 id 为 [A-Za-z0-9_-]，最长 64 字符；仅 compat.requiresToolCallId 为真时发送。
std::string normalizeGeminiToolCallId(std::string_view raw_id) {
  std::string out;
  out.reserve(std::min<size_t>(raw_id.size(), 64));
  for (unsigned char c : raw_id) {
    if (out.size() >= 64) break;
    const bool keep = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || c == '-';
    out.push_back(keep ? static_cast<char>(c) : '_');
  }
  return out;
}

// Gemini 2.5 预算型模型的 effort -> thinkingBudget 默认值；其余预算模型返回 -1（动态预算），与 pi-ai getGoogleBudget 一致。
int64_t defaultGeminiThinkingBudget(std::string_view model_id, std::string_view canonical_effort) {
  std::string level(canonical_effort);
  if (level == "xhigh" || level == "max") level = "high";
  const std::string id(model_id);
  if (id.find("2.5-pro") != std::string::npos) {
    if (level == "minimal") return 128;
    if (level == "low") return 2048;
    if (level == "medium") return 8192;
    if (level == "high") return 32768;
  } else if (id.find("2.5-flash-lite") != std::string::npos) {
    if (level == "minimal") return 512;
    if (level == "low") return 2048;
    if (level == "medium") return 8192;
    if (level == "high") return 24576;
  } else if (id.find("2.5-flash") != std::string::npos) {
    if (level == "minimal") return 128;
    if (level == "low") return 2048;
    if (level == "medium") return 8192;
    if (level == "high") return 24576;
  }
  return -1;
}

}  // namespace

namespace detail {

nlohmann::json serializeGeminiBodyEx(const GenerateRequest& req, const ReasoningWireSpec& reasoning,
                                     const GeminiWireOptions& wire_opts) {
  const auto transformed = transformMessagesForTarget(req, TargetProtocol::Gemini);
  std::string combined_system = req.system_prompt;
  nlohmann::json contents = nlohmann::json::array();

  // 记录历史 tool_call_id -> tool_name 映射，供 Gemini functionResponse 按名称回传
  std::unordered_map<std::string, std::string> call_id_to_name;
  for (const auto& m : transformed.messages) {
    if (m.role == Message::Role::Assistant) {
      for (const auto& b : m.content) {
        if (b.type == ContentBlock::Type::ToolCall && !b.tool_call_id.empty()) {
          call_id_to_name[b.tool_call_id] = b.tool_name;
        }
      }
    }
  }

  auto appendContent = [&](const std::string& role, nlohmann::json parts) {
    if (parts.empty()) return;
    if (!contents.empty() && contents.back()["role"] == role) {
      for (auto& p : parts) contents.back()["parts"].push_back(std::move(p));
    } else {
      contents.push_back({{"role", role}, {"parts", std::move(parts)}});
    }
  };

  for (const auto& m : transformed.messages) {
    if (m.role == Message::Role::System) {
      std::string s;
      for (const auto& b : m.content) {
        if (b.type == ContentBlock::Type::Text && !b.text.empty()) {
          if (!s.empty()) s += "\n\n";
          s += b.text;
        }
      }
      if (!s.empty()) {
        // 仅首段系统提示写入 systemInstruction；中段更新转为 user 侧提醒以保护前缀缓存
        if (contents.empty()) {
          if (!combined_system.empty()) combined_system += "\n\n";
          combined_system += s;
        } else {
          appendContent("user", nlohmann::json::array({{{"text", "<system-reminder>\n" + s + "\n</system-reminder>"}}}));
        }
      }
      continue;
    }

    nlohmann::json parts = nlohmann::json::array();
    if (m.role == Message::Role::Tool) {
      std::string txt;
      for (const auto& b : m.content) {
        if (b.type == ContentBlock::Type::Text && !b.text.empty()) {
          if (!txt.empty()) txt += "\n";
          txt += b.text;
        }
      }
      std::string fn_name = m.tool_call_id;
      if (auto it = call_id_to_name.find(m.tool_call_id); it != call_id_to_name.end() && !it->second.empty()) {
        fn_name = it->second;
      }
      nlohmann::json resp_payload = m.is_error ? nlohmann::json{{"error", txt}} : nlohmann::json{{"result", txt}};
      nlohmann::json fn_resp = {{"name", fn_name}, {"response", std::move(resp_payload)}};
      if (wire_opts.requires_tool_call_id) {
        if (const std::string response_id = normalizeGeminiToolCallId(m.tool_call_id); !response_id.empty()) {
          fn_resp["id"] = response_id;
        }
      }
      parts.push_back({{"functionResponse", std::move(fn_resp)}});

      for (const auto& b : m.content) {
        if (b.type == ContentBlock::Type::Image) {
          if (b.image_offloaded) {
            parts.push_back({{"text", "[Image offloaded: " + (b.file_name.empty() ? b.image_hash : b.file_name) + "]"}});
          } else if (!b.text.empty()) {
            parts.push_back({
                {"inlineData", {
                    {"mimeType", b.image_media_type.empty() ? "image/png" : b.image_media_type},
                    {"data", b.text},
                }},
            });
          }
        }
      }
      appendContent("user", std::move(parts));
    } else if (m.role == Message::Role::Assistant) {
      for (const auto& b : m.content) {
        if (b.type == ContentBlock::Type::Reasoning && (!b.text.empty() || !b.signature.empty())) {
          nlohmann::json tp = {{"thought", true}};
          if (!b.text.empty()) tp["text"] = b.text;
          if (!b.signature.empty()) tp["thoughtSignature"] = b.signature;
          parts.push_back(std::move(tp));
        } else if (b.type == ContentBlock::Type::Text && !b.text.empty()) {
          parts.push_back({{"text", b.text}});
        } else if (b.type == ContentBlock::Type::ToolCall) {
          nlohmann::json fc = {
              {"name", b.tool_name},
              {"args", detail::parseToolArgsOrEmpty(b.tool_arguments)},
          };
          if (wire_opts.requires_tool_call_id) {
            if (const std::string call_id = normalizeGeminiToolCallId(b.tool_call_id); !call_id.empty()) {
              fc["id"] = call_id;
            }
          }
          nlohmann::json part = {{"functionCall", std::move(fc)}};
          if (!b.signature.empty()) part["thoughtSignature"] = b.signature;
          parts.push_back(std::move(part));
        }
      }
      appendContent("model", std::move(parts));
    } else {
      for (const auto& b : m.content) {
        if (b.type == ContentBlock::Type::Text && !b.text.empty()) {
          parts.push_back({{"text", b.text}});
        } else if (b.type == ContentBlock::Type::Image) {
          if (b.image_offloaded) {
            parts.push_back({{"text", "[Image offloaded: " + (b.file_name.empty() ? b.image_hash : b.file_name) + "]"}});
          } else if (!b.text.empty()) {
            parts.push_back({
                {"inlineData", {
                    {"mimeType", b.image_media_type.empty() ? "image/png" : b.image_media_type},
                    {"data", b.text},
                }},
            });
          }
        } else if (b.type == ContentBlock::Type::File) {
          parts.push_back({{"text", fileHandleText(b, std::nullopt)}});
        }
      }
      // 跳过空内容 user 消息（如原地续跑的 retry 标记），避免向模型注入空用户轮次
      if (!parts.empty()) appendContent("user", std::move(parts));
    }
  }

  nlohmann::json body = {{"contents", std::move(contents)}};
  if (!combined_system.empty()) {
    body["systemInstruction"] = {{"parts", nlohmann::json::array({{{"text", combined_system}}})}};
  }

  nlohmann::json gen_cfg = nlohmann::json::object();
  if (req.selection.max_tokens > 0) {
    gen_cfg["maxOutputTokens"] = req.selection.max_tokens;
  }
  if (req.selection.temperature.has_value()) {
    gen_cfg["temperature"] = *req.selection.temperature;
  }
  if (reasoning.mode == ReasoningWireSpec::Mode::Enable) {
    if (wire_opts.uses_thinking_level) {
      const std::string& eff = !reasoning.wire_effort.empty() ? reasoning.wire_effort : reasoning.canonical_effort;
      if (const std::string thinking_lvl = toGeminiThinkingLevel(eff); !thinking_lvl.empty()) {
        gen_cfg["thinkingConfig"] = {
            {"includeThoughts", true},
            {"thinkingLevel", thinking_lvl},
        };
      }
    } else {
      int64_t budget = -1;
      if (wire_opts.thinking_budgets != nullptr) {
        if (const auto custom = pickThinkingBudget(*wire_opts.thinking_budgets, reasoning.canonical_effort); custom.has_value()) {
          budget = *custom;
        }
      }
      if (budget == -1) {
        budget = defaultGeminiThinkingBudget(req.selection.model, reasoning.canonical_effort);
      }
      gen_cfg["thinkingConfig"] = {
          {"includeThoughts", true},
          {"thinkingBudget", budget},
      };
    }
  } else if (reasoning.mode == ReasoningWireSpec::Mode::Disable) {
    if (!wire_opts.uses_thinking_level) {
      // 预算型 Gemini（2.5 等）关闭思考固定下发 thinkingBudget=0。
      gen_cfg["thinkingConfig"] = {{"thinkingBudget", 0}};
    } else if (const std::string thinking_lvl = toGeminiThinkingLevel(reasoning.wire_effort); !thinking_lvl.empty()) {
      gen_cfg["thinkingConfig"] = {
          {"includeThoughts", false},
          {"thinkingLevel", thinking_lvl},
      };
    } else if (reasoning.wire_effort.empty() || eqAsciiIgnoreCase(reasoning.wire_effort, "none") ||
               reasoning.wire_effort == "0") {
      // off 档位映射为 "none"/"0"（忽略大小写）或留空且允许关闭时，下发 thinkingBudget=0 关闭默认动态思考
      gen_cfg["thinkingConfig"] = {{"thinkingBudget", 0}};
    }
  }
  if (!gen_cfg.empty()) {
    body["generationConfig"] = std::move(gen_cfg);
  }

  if (!req.tools.empty()) {
    nlohmann::json decls = nlohmann::json::array();
    for (const auto& t : req.tools) {
      nlohmann::json decl = {
          {"name", t.name},
          {"description", t.description},
      };
      if (t.input_schema.is_object() && !t.input_schema.empty()) {
        decl["parameters"] = sanitizeGeminiSchema(t.input_schema);
      }
      decls.push_back(std::move(decl));
    }
    body["tools"] = nlohmann::json::array({{{"functionDeclarations", std::move(decls)}}});
  }
  return body;
}

}  // namespace detail

nlohmann::json ProviderRegistry::serializeGeminiBody(
    const GenerateRequest& req, std::string_view wire_reasoning_effort, bool can_disable_reasoning) {
  detail::GeminiWireOptions wire_opts;
  wire_opts.uses_thinking_level = detail::usesGeminiThinkingLevel(req.selection.model);
  wire_opts.requires_tool_call_id = detail::geminiRequiresToolCallId(req.selection.model);
  return detail::serializeGeminiBodyEx(
      req, detail::makeLegacyReasoningSpec(req.selection.reasoning_effort, wire_reasoning_effort,
                                           can_disable_reasoning),
       wire_opts);
}

void ProviderRegistry::parseGeminiSseEvent(const net::SseEvent& ev,
                                           const ChunkCallback& on_chunk,
                                           GeminiSseState& state) {
  if (ev.data.empty() || ev.data == "[DONE]") return;
  try {
    nlohmann::json j = nlohmann::json::parse(ev.data);
    if (!j.is_object()) return;
    const int64_t ts = nowEpochMs();

    if (j.contains("error") && j["error"].is_object()) {
      const auto& err = j["error"];
      std::string msg = jsonStrOr(err, "message", "Gemini SSE stream error");
      std::string code = jsonStrOr(err, "status");
      state.stream_error = classifySseStreamError(code, std::move(msg));
      return;
    }

    if (j.contains("usageMetadata") && j["usageMetadata"].is_object()) {
      const auto& u = j["usageMetadata"];
      // promptTokenCount 含缓存读取部分，output 合并 thoughtsTokenCount
      const int64_t raw_prompt = jsonInt64Or(u, "promptTokenCount", 0);
      const int64_t cache_read = jsonInt64Or(u, "cachedContentTokenCount", 0);
      const int64_t reasoning = jsonInt64Or(u, "thoughtsTokenCount", 0);
      TokenUsage tu;
      tu.input_tokens = std::max<int64_t>(0, raw_prompt - cache_read);
      tu.output_tokens = jsonInt64Or(u, "candidatesTokenCount", 0) + reasoning;
      tu.cache_read_tokens = cache_read;
      tu.reasoning_tokens = reasoning;
      // totalTokens 取 usageMetadata.totalTokenCount
      tu.total_tokens = jsonInt64Or(u, "totalTokenCount", 0);
      StreamChunk uc;
      uc.kind = StreamChunk::Kind::Usage;
      uc.time_ms = ts;
      uc.usage = tu;
      on_chunk(uc);
    }

    if (!j.contains("candidates") || !j["candidates"].is_array() || j["candidates"].empty()) return;
    const auto& cand = j["candidates"][0];
    if (!cand.is_object()) return;
    if (cand.contains("content") && cand["content"].is_object() &&
        cand["content"].contains("parts") && cand["content"]["parts"].is_array()) {
      for (const auto& part : cand["content"]["parts"]) {
        if (!part.is_object()) continue;
        const bool is_thought = jsonBoolOr(part, "thought", false);
        const std::string thought_sig = jsonStrOr(part, "thoughtSignature");
        const bool has_fn_call = part.contains("functionCall") && part["functionCall"].is_object();

        // 非 functionCall 部分的 thoughtSignature 归属到思考块
        if (!has_fn_call && !thought_sig.empty()) {
          if (state.reasoning_block_idx < 0) state.reasoning_block_idx = state.next_block_idx++;
          StreamChunk sc;
          sc.kind = StreamChunk::Kind::ReasoningSignature;
          sc.time_ms = ts;
          sc.index = state.reasoning_block_idx;
          sc.text = thought_sig;
          sc.replace_signature = true;
          on_chunk(sc);
        }

        const std::string txt = jsonStrOr(part, "text");
        if (!txt.empty()) {
          StreamChunk c;
          c.time_ms = ts;
          c.text = txt;
          if (is_thought) {
            if (state.reasoning_block_idx < 0) state.reasoning_block_idx = state.next_block_idx++;
            c.kind = StreamChunk::Kind::ReasoningDelta;
            c.index = state.reasoning_block_idx;
          } else {
            if (state.text_block_idx < 0) state.text_block_idx = state.next_block_idx++;
            c.kind = StreamChunk::Kind::TextDelta;
            c.index = state.text_block_idx;
          }
          on_chunk(c);
        }

        if (has_fn_call) {
          const auto& fc = part["functionCall"];
          const std::string fname = jsonStrOr(fc, "name");
          std::string cid = jsonStrOr(fc, "id");
          if (cid.empty()) {
            cid = "gemini_call_" + std::to_string(++state.tool_call_seq);
          }
          const int blk_idx = state.next_block_idx++;
          state.saw_tool_call = true;

          StreamChunk sc;
          sc.kind = StreamChunk::Kind::ToolCallStart;
          sc.time_ms = ts;
          sc.index = blk_idx;
          sc.call_id = cid;
          sc.tool_name = fname;
          on_chunk(sc);

          // 若该 functionCall part 携带 thoughtSignature，则直接挂在对应工具调用块上供多轮回放
          if (!thought_sig.empty()) {
            StreamChunk sigc;
            sigc.kind = StreamChunk::Kind::ReasoningSignature;
            sigc.time_ms = ts;
            sigc.index = blk_idx;
            sigc.text = thought_sig;
            sigc.replace_signature = true;
            on_chunk(sigc);
          }

          std::string args_str = "{}";
          if (fc.contains("args") && (fc["args"].is_object() || fc["args"].is_array())) {
            args_str = fc["args"].dump();
          }
          StreamChunk dc;
          dc.kind = StreamChunk::Kind::ToolCallDelta;
          dc.time_ms = ts;
          dc.index = blk_idx;
          dc.call_id = cid;
          dc.tool_name = fname;
          dc.text = std::move(args_str);
          on_chunk(dc);
        }
      }
    }

    const std::string raw = jsonStrOr(cand, "finishReason");
    if (!raw.empty()) {
      StreamChunk fc;
      fc.kind = StreamChunk::Kind::FinishReason;
      fc.time_ms = ts;
      if (state.saw_tool_call) {
        fc.finish_reason = "tool_calls";
      } else if (raw == "STOP") {
        fc.finish_reason = "stop";
      } else if (raw == "MAX_TOKENS") {
        fc.finish_reason = "length";
      } else {
        fc.finish_reason = raw;
      }
      on_chunk(fc);
    }
  } catch (const nlohmann::json::exception&) {
    return;
  }
}

}  // namespace dsh::llm
