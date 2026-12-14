#include "compat/session_export.h"

#include <sstream>

namespace dsh::compat {

namespace {

std::string joinMessageText(const nlohmann::json& msg) {
  if (!msg.is_object() || !msg.contains("content")) return {};
  if (msg["content"].is_string()) return msg["content"].get<std::string>();
  if (!msg["content"].is_array()) return {};
  std::string out;
  for (const auto& blk : msg["content"]) {
    if (!blk.is_object()) continue;
    const std::string bt = blk.value("type", std::string{});
    if (bt == "text" && blk.contains("text") && blk["text"].is_string()) {
      if (!out.empty()) out.push_back('\n');
      out.append(blk["text"].get<std::string>());
    }
  }
  return out;
}

std::string joinMessageReasoning(const nlohmann::json& msg) {
  if (!msg.is_object() || !msg.contains("content") || !msg["content"].is_array()) return {};
  std::string out;
  for (const auto& blk : msg["content"]) {
    if (blk.is_object() && blk.value("type", std::string{}) == "reasoning" &&
        blk.contains("text") && blk["text"].is_string()) {
      if (!out.empty()) out.push_back('\n');
      out.append(blk["text"].get<std::string>());
    }
  }
  return out;
}

std::string makeSafeFence(std::string_view body) {
  size_t max_run = 0;
  size_t cur = 0;
  for (char c : body) {
    if (c == '`') {
      ++cur;
      if (cur > max_run) max_run = cur;
    } else {
      cur = 0;
    }
  }
  return std::string(std::max<size_t>(3, max_run + 1), '`');
}

}  // namespace

std::string exportSessionLog(const SessionHeader& header,
                             const std::vector<SessionEvent>& events,
                             SessionExportFormat format,
                             const SessionExportOptions& opts) {
  auto shouldIncludeEvent = [&](const SessionEvent& ev) {
    if (!opts.include_tool_calls && (ev.type == "tool/call" || ev.type == "tool/result")) return false;
    return true;
  };

  if (format == SessionExportFormat::Jsonl) {
    std::ostringstream oss;
    nlohmann::json hdr = {
        {"type", "session/header"},
        {"id", header.id},
        {"version", 4},
        {"createdAt", header.created_at_ms},
    };
    if (header.cwd.has_value()) hdr["cwd"] = *header.cwd;
    if (header.agent_preset.has_value()) hdr["agentPreset"] = *header.agent_preset;
    oss << hdr.dump() << '\n';
    for (const auto& ev : events) {
      if (!shouldIncludeEvent(ev)) continue;
      oss << nlohmann::json{
                 {"seq", ev.seq},
                 {"type", ev.type},
                 {"ts", ev.time_ms},
                 {"data", ev.data},
             }
                 .dump()
          << '\n';
    }
    return oss.str();
  }

  if (format == SessionExportFormat::Json) {
    nlohmann::json evs = nlohmann::json::array();
    for (const auto& ev : events) {
      if (!shouldIncludeEvent(ev)) continue;
      evs.push_back({
          {"seq", ev.seq},
          {"type", ev.type},
          {"ts", ev.time_ms},
          {"data", ev.data},
      });
    }
    nlohmann::json doc = {
        {"version", 4},
        {"sessionId", header.id},
        {"createdAt", header.created_at_ms},
        {"cwd", header.cwd.value_or("")},
        {"events", std::move(evs)},
    };
    return doc.dump(2) + "\n";
  }

  // Markdown 导出格式（动态围栏长度防内容含 ``` 破坏排版，支持从 assistant/attempt 与 assistant/message 提取真实用量）
  std::ostringstream md;
  md << "# Session " << header.id << "\n\n";
  if (header.cwd.has_value() && !header.cwd->empty()) {
    md << "- **Workspace**: `" << *header.cwd << "`\n";
  }
  if (header.agent_preset.has_value() && !header.agent_preset->empty()) {
    md << "- **Preset**: `" << *header.agent_preset << "`\n";
  }
  md << "\n---\n\n";

  for (const auto& ev : events) {
    if (ev.type == "user/message" && ev.data.is_object()) {
      const std::string text = joinMessageText(ev.data.value("message", nlohmann::json::object()));
      if (!text.empty()) {
        md << "## User\n\n" << text << "\n\n";
      }
    } else if (ev.type == "assistant/message" && ev.data.is_object()) {
      const auto msg = ev.data.value("message", nlohmann::json::object());
      if (opts.include_thinking) {
        const std::string thinking = joinMessageReasoning(msg);
        if (!thinking.empty()) {
          md << "<details>\n<summary>Thinking</summary>\n\n" << thinking << "\n\n</details>\n\n";
        }
      }
      const std::string text = joinMessageText(msg);
      if (!text.empty()) {
        md << "## Assistant\n\n" << text << "\n\n";
      }
      if (opts.include_usage && ev.data.contains("usage") && ev.data["usage"].is_object()) {
        md << "> Usage: `" << ev.data["usage"].dump() << "`\n\n";
      }
    } else if (opts.include_usage && ev.type == "assistant/attempt" && ev.data.is_object() &&
               ev.data.contains("usage") && ev.data["usage"].is_object()) {
      md << "> Usage: `" << ev.data["usage"].dump() << "`\n\n";
    } else if (opts.include_tool_calls && ev.type == "tool/call" && ev.data.is_object()) {
      const std::string arg_txt = ev.data.contains("arguments") && ev.data["arguments"].is_string()
                                      ? ev.data["arguments"].get<std::string>()
                                      : "{}";
      const std::string fence = makeSafeFence(arg_txt);
      md << "### Tool Call: `" << ev.data.value("name", std::string{"tool"}) << "`\n\n"
         << fence << "json\n" << arg_txt << "\n" << fence << "\n\n";
    } else if (opts.include_tool_calls && ev.type == "tool/result" && ev.data.is_object()) {
      const std::string text = joinMessageText(ev.data.value("message", nlohmann::json::object()));
      if (!text.empty()) {
        const std::string fence = makeSafeFence(text);
        md << "<details>\n<summary>Tool Result</summary>\n\n" << fence << "\n"
           << text << "\n" << fence << "\n\n</details>\n\n";
      }
    }
  }
  return md.str();
}

}  // namespace dsh::compat
