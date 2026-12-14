#include "proto/rpc/acp_codec.h"

#include "base/crypto.h"
#include "proto/rpc/jsonrpc_peer.h"

#include <algorithm>

namespace dsh::proto::rpc {

namespace {

std::string toBase64Url(std::string_view input) {
  std::span<const uint8_t> bytes(reinterpret_cast<const uint8_t*>(input.data()), input.size());
  std::string b64 = crypto::toBase64(bytes);
  for (char& c : b64) {
    if (c == '+') c = '-';
    else if (c == '/') c = '_';
  }
  while (!b64.empty() && b64.back() == '=') {
    b64.pop_back();
  }
  return b64;
}

std::optional<std::string> fromBase64Url(std::string_view input) {
  if (input.empty()) return std::nullopt;
  std::string std_b64;
  std_b64.reserve(input.size() + 4);
  for (char c : input) {
    if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9')) {
      std_b64.push_back(c);
    } else if (c == '-') {
      std_b64.push_back('+');
    } else if (c == '_') {
      std_b64.push_back('/');
    } else {
      return std::nullopt;
    }
  }
  while ((std_b64.size() % 4) != 0) {
    std_b64.push_back('=');
  }
  auto bytes = crypto::fromBase64(std_b64);
  if (!bytes.has_value()) return std::nullopt;
  return std::string(reinterpret_cast<const char*>(bytes->data()), bytes->size());
}

std::optional<nlohmann::json> convertContentBlockToAcp(
    const nlohmann::json& block,
    const compat::AttachmentStore* attachments) {
  if (!block.is_object()) return std::nullopt;
  const std::string btype = block.value("type", "");
  if (btype == "text") {
    const std::string text = block.value("text", "");
    if (text.empty()) return std::nullopt;
    return nlohmann::json{{"type", "text"}, {"text", text}};
  }
  if (btype == "image" && attachments != nullptr) {
    std::string hash;
    std::string mime = block.value("mediaType", "image/png");
    if (block.contains("attachment") && block["attachment"].is_object()) {
      hash = block["attachment"].value("attachmentId", block["attachment"].value("id", ""));
      mime = block["attachment"].value("mediaType", mime);
    } else {
      hash = block.value("imageHash", "");
    }
    if (hash.starts_with("sha256:")) hash.erase(0, 7);
    if (!hash.empty()) {
      if (auto bytes = attachments->getBytes(hash); bytes) {
        return nlohmann::json{
            {"type", "image"},
            {"mimeType", mime},
            {"data", crypto::toBase64(*bytes)},
        };
      }
    }
  }
  return std::nullopt;
}

nlohmann::json parseToolRawInput(const std::string& raw_args) {
  if (raw_args.empty()) return nlohmann::json::object();
  auto parsed = nlohmann::json::parse(raw_args, nullptr, false);
  if (parsed.is_discarded()) return raw_args;
  return parsed;
}

}  // namespace

std::string acpTurnEndToStopReason(const nlohmann::json& turn_end_reason, bool explicitly_cancelled) {
  if (explicitly_cancelled) return "cancelled";
  if (!turn_end_reason.is_object()) return "end_turn";
  const std::string kind = turn_end_reason.value("kind", "completed");
  if (kind == "max-tokens") return "max_tokens";
  if (kind == "interrupted") return "cancelled";
  return "end_turn";
}

std::vector<nlohmann::json> buildAcpSessionUpdates(
    const compat::SessionEvent& event,
    const compat::AttachmentStore* attachments,
    std::optional<int> context_window_tokens,
    std::optional<int64_t> used_context_tokens) {
  std::vector<nlohmann::json> updates;

  if (event.type == "assistant/message" && event.data.is_object() &&
      event.data.contains("message") && event.data["message"].is_object()) {
    const auto& msg = event.data["message"];
    const std::string msg_id = msg.value("id", "");
    if (msg.contains("content") && msg["content"].is_array()) {
      for (const auto& block : msg["content"]) {
        if (!block.is_object()) continue;
        const std::string btype = block.value("type", "");
        if (btype == "reasoning") {
          const std::string rtext = block.value("text", "");
          if (!rtext.empty()) {
            updates.push_back({
                {"sessionUpdate", "agent_thought_chunk"},
                {"messageId", msg_id},
                {"content", {{"type", "text"}, {"text", rtext}}},
            });
          }
          continue;
        }
        if (auto converted = convertContentBlockToAcp(block, attachments); converted.has_value()) {
          updates.push_back({
              {"sessionUpdate", "agent_message_chunk"},
              {"messageId", msg_id},
              {"content", std::move(*converted)},
          });
        }
      }
    }
    if (event.data.contains("usage") && event.data["usage"].is_object() &&
        context_window_tokens.has_value() && *context_window_tokens > 0 &&
        used_context_tokens.has_value()) {
      updates.push_back({
          {"sessionUpdate", "usage_update"},
          {"used", *used_context_tokens},
          {"size", *context_window_tokens},
      });
    }
    return updates;
  }

  if (event.type == "tool/call" && event.data.is_object()) {
    const std::string tool_name = event.data.value("name", "");
    const std::string raw_args = event.data.value("arguments", "");
    const nlohmann::json parsed_in = parseToolRawInput(raw_args);
    std::string kind = "other";
    if (tool_name == "read_file" || tool_name == "list_dir") kind = "read";
    else if (tool_name == "edit_file" || tool_name == "write_file") kind = "edit";
    else if (tool_name == "find_files" || tool_name == "grep_files" || tool_name == "web_search") kind = "search";
    else if (tool_name == "shell" || tool_name == "terminal_exec") kind = "execute";

    nlohmann::json tc = {
        {"sessionUpdate", "tool_call"},
        {"toolCallId", event.data.value("callId", "")},
        {"title", tool_name},
        {"kind", kind},
        {"status", "in_progress"},
        {"rawInput", parsed_in},
    };
    if (parsed_in.is_object() && parsed_in.contains("path") && parsed_in["path"].is_string()) {
      nlohmann::json loc = {{"path", parsed_in["path"].get<std::string>()}};
      if (parsed_in.contains("start_line") && parsed_in["start_line"].is_number_integer()) {
        loc["line"] = parsed_in["start_line"].get<int64_t>();
      }
      tc["locations"] = nlohmann::json::array({std::move(loc)});
    }
    updates.push_back(std::move(tc));
    return updates;
  }

  if (event.type == "tool/result" && event.data.is_object() &&
      event.data.contains("message") && event.data["message"].is_object()) {
    const auto& msg = event.data["message"];
    nlohmann::json content_arr = nlohmann::json::array();
    if (msg.contains("content") && msg["content"].is_array()) {
      for (const auto& b : msg["content"]) {
        if (auto converted = convertContentBlockToAcp(b, attachments); converted.has_value()) {
          content_arr.push_back({
              {"type", "content"},
              {"content", std::move(*converted)},
          });
        }
      }
    }
    updates.push_back({
        {"sessionUpdate", "tool_call_update"},
        {"toolCallId", msg.value("toolCallId", "")},
        {"status", msg.value("isError", false) ? "failed" : "completed"},
        {"content", std::move(content_arr)},
    });
    return updates;
  }

  if ((event.type == "todo/write" || event.type == "todo/update") && event.data.is_object() &&
      event.data.contains("todos") && event.data["todos"].is_array()) {
    nlohmann::json entries = nlohmann::json::array();
    for (const auto& td : event.data["todos"]) {
      if (!td.is_object()) continue;
      std::string status = td.value("status", "pending");
      if (status != "pending" && status != "in_progress" && status != "completed") {
        status = "pending";
      }
      entries.push_back({
          {"content", td.value("content", td.value("title", ""))},
          {"priority", "medium"},
          {"status", status},
      });
    }
    updates.push_back({
        {"sessionUpdate", "plan"},
        {"entries", std::move(entries)},
    });
  }

  return updates;
}

void parseAcpPromptBlocks(const nlohmann::json& prompt_array,
                          bool image_enabled,
                          compat::AttachmentStore* attachments,
                          std::string& out_text,
                          std::vector<llm::ContentBlock>& out_extra_blocks) {
  if (!prompt_array.is_array() || prompt_array.empty()) {
    throw JsonRpcErrorException::invalidParams("prompt must be a non-empty array of content blocks");
  }
  out_text.clear();
  out_extra_blocks.clear();

  for (const auto& blk : prompt_array) {
    if (!blk.is_object() || !blk.contains("type") || !blk["type"].is_string()) {
      throw JsonRpcErrorException::invalidParams("prompt block requires a string type");
    }
    const std::string btype = blk["type"].get<std::string>();
    if (btype == "text") {
      if (!blk.contains("text") || !blk["text"].is_string()) {
        throw JsonRpcErrorException::invalidParams("text prompt block requires string text");
      }
      out_text.append(blk["text"].get<std::string>());
    } else if (btype == "image") {
      if (!image_enabled) {
        throw JsonRpcErrorException::invalidParams("image prompts are not supported by the active model");
      }
      if (!attachments) {
        throw JsonRpcErrorException::internalError("attachment store unavailable");
      }
      if (!blk.contains("mimeType") || !blk["mimeType"].is_string() ||
          !blk.contains("data") || !blk["data"].is_string()) {
        throw JsonRpcErrorException::invalidParams("image prompt block requires string mimeType and base64 data");
      }
      const std::string mime = blk["mimeType"].get<std::string>();
      const std::string data_b64 = blk["data"].get<std::string>();
      if (mime.empty() || data_b64.empty()) {
        throw JsonRpcErrorException::invalidParams("image prompt block requires mimeType and base64 data");
      }
      auto decoded = crypto::fromBase64(data_b64);
      if (!decoded.has_value() || decoded->empty()) {
        throw JsonRpcErrorException::invalidParams("invalid base64 data in image prompt block");
      }
      auto info = compat::inspectImageBytes(*decoded);
      if (!info || info->media_type != mime) {
        throw JsonRpcErrorException::invalidParams("image bytes do not match declared mimeType");
      }
      auto saved_hash = attachments->putBytes(*decoded);
      if (!saved_hash) {
        throw JsonRpcErrorException::internalError(saved_hash.error().message);
      }
      llm::ContentBlock cb;
      cb.type = llm::ContentBlock::Type::Image;
      cb.image_media_type = info->media_type;
      cb.image_hash = compat::canonicalAttachmentId(saved_hash.value());
      cb.image_width = info->width;
      cb.image_height = info->height;
      cb.file_bytes = info->bytes;
      out_extra_blocks.push_back(std::move(cb));
    } else if (btype == "resource_link") {
      if (!blk.contains("uri") || !blk["uri"].is_string() || blk["uri"].get<std::string>().empty()) {
        throw JsonRpcErrorException::invalidParams("resource_link prompt block requires a non-empty string uri");
      }
      const std::string uri = blk["uri"].get<std::string>();
      const std::string name = blk.contains("name") && blk["name"].is_string() ? blk["name"].get<std::string>() : "";
      // 对齐原版 @deepseek-ai/dsh-acp/src/content.ts resourceLinkText：\n[resource_link name="..." uri="..."]\n
      out_text.append("\n[resource_link name=");
      out_text.append(nlohmann::json(name).dump());
      out_text.append(" uri=");
      out_text.append(nlohmann::json(uri).dump());
      out_text.append("]\n");
    } else {
      throw JsonRpcErrorException::invalidParams("unsupported ACP prompt block type: " + btype);
    }
  }
}

std::string encodeAcpSessionCursor(int64_t created_at_ms, std::string_view session_id) {
  nlohmann::json arr = nlohmann::json::array({created_at_ms, std::string(session_id)});
  return toBase64Url(arr.dump());
}

std::optional<std::pair<int64_t, std::string>> decodeAcpSessionCursor(std::string_view cursor) {
  auto raw = fromBase64Url(cursor);
  if (!raw.has_value()) return std::nullopt;
  auto arr = nlohmann::json::parse(*raw, nullptr, false);
  if (arr.is_discarded() || !arr.is_array() || arr.size() != 2) return std::nullopt;
  if (!arr[0].is_number_integer() || !arr[1].is_string()) return std::nullopt;
  const int64_t ts = arr[0].get<int64_t>();
  const std::string sid = arr[1].get<std::string>();
  if (ts < 0 || sid.empty()) return std::nullopt;
  if (encodeAcpSessionCursor(ts, sid) != cursor) return std::nullopt;
  return std::make_pair(ts, sid);
}

nlohmann::json buildAcpConfigOptions(const llm::ProviderRegistry& providers,
                                     const llm::ModelSelection& current) {
  nlohmann::json groups = nlohmann::json::array();
  bool found_current = false;

  for (const auto& pinfo : providers.listProviders()) {
    const std::string& pid = pinfo.id;
    nlohmann::json entries = nlohmann::json::array();
    for (const auto& m : pinfo.models) {
      const std::string val = nlohmann::json::array({pid, m.id}).dump();
      if (pid == current.provider && m.id == current.model) {
        found_current = true;
      }
      nlohmann::json item = {
          {"value", val},
          {"name", m.name.empty() ? m.id : m.name},
      };
      entries.push_back(std::move(item));
    }
    if (!entries.empty()) {
      groups.push_back({
          {"group", pid},
          {"name", pinfo.display_name.empty() ? pid : pinfo.display_name},
          {"options", std::move(entries)},
      });
    }
  }

  const std::string current_val = nlohmann::json::array({current.provider, current.model}).dump();
  if (!found_current && !current.provider.empty() && !current.model.empty()) {
    groups.push_back({
        {"group", current.provider},
        {"name", current.provider},
        {"options", nlohmann::json::array({{{"value", current_val}, {"name", current.model}}})},
    });
  }

  nlohmann::json options = nlohmann::json::array();
  options.push_back({
      {"id", "model"},
      {"name", "Model"},
      {"category", "model"},
      {"type", "select"},
      {"currentValue", current_val},
      {"options", std::move(groups)},
  });

  if (auto mdef = providers.findModelDefinition(current.provider, current.model);
      mdef.has_value() && (mdef->has_reasoning_efforts || !mdef->reasoning_efforts.empty())) {
    nlohmann::json efforts = nlohmann::json::array();
    efforts.push_back({{"value", ""}, {"name", "Provider default"}});
    if (!mdef->reasoning_efforts.empty()) {
      for (const auto& [eff_id, _] : mdef->reasoning_efforts) {
        if (!eff_id.empty()) {
          efforts.push_back({{"value", eff_id}, {"name", eff_id}});
        }
      }
    } else {
      efforts.push_back({{"value", "low"}, {"name", "Low"}});
      efforts.push_back({{"value", "medium"}, {"name", "Medium"}});
      efforts.push_back({{"value", "high"}, {"name", "High"}});
    }
    options.push_back({
        {"id", "reasoning_effort"},
        {"name", "Reasoning effort"},
        {"category", "thought_level"},
        {"type", "select"},
        {"currentValue", current.reasoning_effort},
        {"options", std::move(efforts)},
    });
  }

  return options;
}

std::optional<std::pair<std::string, std::string>> parseAcpModelValue(std::string_view raw_value) {
  auto arr = nlohmann::json::parse(raw_value, nullptr, false);
  if (arr.is_discarded() || !arr.is_array() || arr.size() != 2) return std::nullopt;
  if (!arr[0].is_string() || !arr[1].is_string()) return std::nullopt;
  const std::string p = arr[0].get<std::string>();
  const std::string m = arr[1].get<std::string>();
  if (p.empty() || m.empty()) return std::nullopt;
  return std::make_pair(p, m);
}

}  // namespace dsh::proto::rpc
