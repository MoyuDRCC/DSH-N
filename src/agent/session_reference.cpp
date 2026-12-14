#include "agent/session_reference.h"

#include "base/utf.h"

#include <algorithm>
#include <cctype>
#include <sstream>
#include <unordered_set>

namespace dsh::agent {

namespace {

bool isSessionIdChar(char c) noexcept {
  return std::isalnum(static_cast<unsigned char>(c)) || c == '-' || c == '_';
}

std::string normalizeWs(std::string_view p) {
  std::string out(p);
  for (char& c : out) {
    if (c == '\\') c = '/';
#ifdef _WIN32
    c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
#endif
  }
  while (out.size() > 1 && out.back() == '/') out.pop_back();
  return out;
}

std::string xmlEscapeAttr(std::string_view s) {
  std::string out;
  out.reserve(s.size());
  for (char c : s) {
    switch (c) {
      case '&': out += "&amp;"; break;
      case '"': out += "&quot;"; break;
      case '<': out += "&lt;"; break;
      case '>': out += "&gt;"; break;
      default: out.push_back(c); break;
    }
  }
  return out;
}

std::string neutralizeClosingTag(std::string s) {
  constexpr std::string_view kClose = "</referenced-session>";
  size_t pos = 0;
  while ((pos = s.find(kClose, pos)) != std::string::npos) {
    s.replace(pos, kClose.size(), "&lt;/referenced-session&gt;");
    pos += 27;
  }
  return s;
}

std::string extractMsgText(const nlohmann::json& ev_data) {
  if (!ev_data.is_object() || !ev_data.contains("message") || !ev_data["message"].is_object()) return {};
  const auto& msg = ev_data["message"];
  if (!msg.contains("content")) return {};
  if (msg["content"].is_string()) return msg["content"].get<std::string>();
  if (!msg["content"].is_array()) return {};
  std::string out;
  for (const auto& b : msg["content"]) {
    if (b.is_object() && b.contains("type") && b["type"].is_string() && b["type"].get<std::string>() == "text" &&
        b.contains("text") && b["text"].is_string()) {
      if (!out.empty()) out.push_back('\n');
      out.append(b["text"].get<std::string>());
    }
  }
  return out;
}

}  // namespace

std::vector<std::string> extractReferencedSessionIds(std::string_view prompt_text) {
  constexpr std::string_view kScheme = "dsh-session://";
  std::vector<std::string> ids;
  std::unordered_set<std::string> seen;
  size_t pos = 0;
  while ((pos = prompt_text.find(kScheme, pos)) != std::string_view::npos) {
    pos += kScheme.size();
    size_t end = pos;
    while (end < prompt_text.size() && isSessionIdChar(prompt_text[end])) ++end;
    if (end > pos) {
      std::string id(prompt_text.substr(pos, end - pos));
      if (seen.insert(id).second) ids.push_back(std::move(id));
    }
    pos = end;
  }
  return ids;
}

std::string buildSessionReferenceContextXml(const compat::SessionStore& store,
                                            std::string_view prompt_text,
                                            std::string_view caller_workspace,
                                            size_t max_chars_per_session) {
  const auto ids = extractReferencedSessionIds(prompt_text);
  if (ids.empty()) return {};

  auto all = store.listSessions();
  if (!all) return {};
  const std::string ws_key = normalizeWs(caller_workspace);

  std::ostringstream xml;
  for (const auto& id : ids) {
    for (const auto& s : all.value()) {
      if (s.header.id != id) continue;
      if (!ws_key.empty() && (!s.header.cwd.has_value() || s.header.cwd->empty() ||
                              normalizeWs(*s.header.cwd) != ws_key)) {
        continue;
      }
      auto loaded = store.readSession(s.log_path);
      if (!loaded) break;

      std::ostringstream transcript;
      for (const auto& ev : loaded.value().events) {
        if (ev.type == "user/message") {
          const std::string t = extractMsgText(ev.data);
          if (!t.empty()) transcript << "[User]\n" << t << "\n\n";
        } else if (ev.type == "assistant/message") {
          const std::string t = extractMsgText(ev.data);
          if (!t.empty()) transcript << "[Assistant]\n" << t << "\n\n";
        }
      }
      const std::string body = neutralizeClosingTag(
          utf::truncateUtf8Safe(transcript.str(), max_chars_per_session, "\n...[truncated]"));
      xml << "<referenced-session id=\"" << xmlEscapeAttr(id) << "\" title=\"" << xmlEscapeAttr(s.title) << "\">\n"
          << body << "\n</referenced-session>\n";
      break;
    }
  }
  return xml.str();
}

}  // namespace dsh::agent
