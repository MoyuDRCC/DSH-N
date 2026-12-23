#include "llm/output_cap.h"

#include "base/utf.h"

#include <algorithm>
#include <cmath>
#include <string>

namespace dsh::llm {
namespace {

inline constexpr int64_t kCharsPerToken = 4;
inline constexpr int64_t kBlockOverhead = 4;
inline constexpr int64_t kRoleOverhead = 4;
inline constexpr int64_t kMarginTokens = 32768;
inline constexpr int64_t kMinRequestTokens = 1024;

int64_t ceilDiv4(int64_t chars) { return chars <= 0 ? 0 : (chars + kCharsPerToken - 1) / kCharsPerToken; }
int64_t utf16Len(std::string_view s) { return static_cast<int64_t>(utf::utf8ToUtf16(s).size()); }

std::string trimText(std::string_view s) {
  size_t begin = 0;
  size_t end = s.size();
  while (begin < end && (s[begin] == ' ' || s[begin] == '\t' || s[begin] == '\r' || s[begin] == '\n')) ++begin;
  while (end > begin && (s[end - 1] == ' ' || s[end - 1] == '\t' || s[end - 1] == '\r' || s[end - 1] == '\n')) --end;
  return std::string(s.substr(begin, end - begin));
}

std::string blockJson(const ContentBlock& block) {
  Message probe;
  probe.id = "estimate-probe";
  probe.content.push_back(block);
  const nlohmann::json j = messageToJson(probe);
  if (!j.contains("content") || !j["content"].is_array() || j["content"].empty()) return "{}";
  nlohmann::json b = j["content"][0];
  if (block.type == ContentBlock::Type::Image && b.is_object()) b.erase("offloaded");
  return b.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
}

int64_t estimateContent(const std::vector<ContentBlock>& blocks) {
  int64_t tokens = 0;
  for (const auto& b : blocks) {
    switch (b.type) {
      case ContentBlock::Type::Text:
      case ContentBlock::Type::Reasoning:
        tokens += ceilDiv4(utf16Len(b.text)) + kBlockOverhead;
        break;
      case ContentBlock::Type::ToolCall:
        tokens += ceilDiv4(utf16Len(b.tool_name)) + ceilDiv4(utf16Len(b.tool_arguments)) + kBlockOverhead;
        break;
      default:
        tokens += kBlockOverhead + ceilDiv4(utf16Len(blockJson(b)));
        break;
    }
  }
  return tokens;
}

int64_t estimateSystem(const Message& msg) {
  int64_t characters = 0;
  for (const auto& b : msg.content) {
    const std::string text = b.type == ContentBlock::Type::Text ? trimText(b.text) : blockJson(b);
    if (text.empty()) continue;
    if (characters > 0) characters += 2;
    characters += utf16Len(text);
  }
  return characters == 0 ? 0 : ceilDiv4(characters) + kRoleOverhead;
}

int64_t estimateToolList(const std::vector<ToolSchema>& tools) {
  if (tools.empty()) return 0;
  nlohmann::json arr = nlohmann::json::array();
  for (const auto& t : tools) {
    arr.push_back({{"name", t.name}, {"description", t.description}, {"parameters", t.input_schema}});
  }
  return ceilDiv4(utf16Len(arr.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace))) + kBlockOverhead;
}

}  // namespace

int64_t estimateMessageInputTokens(const Message& msg) {
  if (msg.role == Message::Role::System) return estimateSystem(msg);
  return estimateContent(msg.content) + kRoleOverhead;
}

int64_t estimateRequestInputTokens(const GenerateRequest& req) {
  int64_t total = estimateToolList(req.tools);
  if (!req.system_prompt.empty()) {
    total += ceilDiv4(utf16Len(req.system_prompt)) + kRoleOverhead;
  }
  for (const auto& m : req.messages) total += estimateMessageInputTokens(m);
  return total;
}

int64_t fittedOutputCap(int64_t max_tokens, int64_t context_window, int64_t input_tokens) {
  const int64_t room = context_window - input_tokens;
  const double margin = std::min<double>(static_cast<double>(kMarginTokens),
                                         static_cast<double>(room) / 4.0);
  const int64_t capped = static_cast<int64_t>(std::floor(static_cast<double>(room) - margin));
  return std::min<int64_t>(max_tokens, capped);
}

int64_t fittedRequestCap(int64_t max_tokens, int64_t context_window, int64_t input_tokens) {
  const int64_t fitted = fittedOutputCap(max_tokens, context_window, input_tokens);
  return std::max<int64_t>(std::min<int64_t>(kMinRequestTokens, max_tokens), fitted);
}

int64_t inputBudget(int64_t min_summary_tokens, int64_t context_window) {
  const int64_t room =
      min_summary_tokens <= kMarginTokens * 3
          ? static_cast<int64_t>(std::ceil(static_cast<double>(min_summary_tokens) * 4.0 / 3.0))
          : min_summary_tokens + kMarginTokens;
  return context_window - room;
}

}  // namespace dsh::llm
