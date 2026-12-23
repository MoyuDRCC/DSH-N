#pragma once

// extended_protocols.cpp 拆分后的内部共享辅助：文本规范化、推理参数与图片 data URL。
#include "llm/extended_protocols.h"

#include "base/crypto.h"

#include <cctype>
#include <string>
#include <string_view>

namespace dsh::llm::detail {

inline std::string trimCopy(std::string_view s) {
  while (!s.empty() && std::isspace(static_cast<unsigned char>(s.front()))) s.remove_prefix(1);
  while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back()))) s.remove_suffix(1);
  return std::string(s);
}

inline std::string lowerCopy(std::string_view s) {
  std::string out;
  out.reserve(s.size());
  for (char c : s) out.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
  return out;
}

inline bool containsInsensitive(std::string_view s, std::string_view needle) {
  return lowerCopy(s).find(lowerCopy(needle)) != std::string::npos;
}

inline std::string joinMessageText(const Message& m) {
  std::string text;
  for (const auto& b : m.content) {
    if (b.type != ContentBlock::Type::Text) continue;
    if (!text.empty()) text.push_back('\n');
    text += b.text;
  }
  return text;
}

inline std::string reasoningEffort(const ReasoningWireSpec& r) {
  if (r.mode == ReasoningWireSpec::Mode::Enable) return !r.wire_effort.empty() ? r.wire_effort : r.canonical_effort;
  if (r.mode == ReasoningWireSpec::Mode::Disable) return r.wire_effort;
  return {};
}

inline nlohmann::json parseArgsObject(std::string_view raw) {
  if (raw.empty()) return nlohmann::json::object();
  auto parsed = nlohmann::json::parse(raw, nullptr, false);
  return (parsed.is_object() || parsed.is_array()) ? parsed : nlohmann::json::object();
}

inline std::string dataUrl(std::string_view mime, std::string_view base64) {
  return "data:" + std::string(mime.empty() ? "image/png" : mime) + ";base64," + std::string(base64);
}

inline std::string mistralToolId(std::string_view raw) {
  std::string normalized;
  for (char c : raw) if (std::isalnum(static_cast<unsigned char>(c))) normalized.push_back(c);
  if (normalized.size() == 9) return normalized;
  const std::string hash = crypto::sha256Hex(normalized.empty() ? std::string(raw) : normalized);
  return hash.substr(0, 9);
}

inline std::string inspectSseEvent(const nlohmann::json& j, std::string_view fallback) {
  const auto it = j.find("type");
  return (it != j.end() && it->is_string()) ? it->get<std::string>() : std::string(fallback);
}

}  // namespace dsh::llm::detail
