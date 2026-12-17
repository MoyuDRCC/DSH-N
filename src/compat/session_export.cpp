#include "compat/session_export.h"

#include "compat/session_store.h"

#include <algorithm>
#include <initializer_list>
#include <optional>
#include <sstream>
#include <unordered_map>
#include <variant>

namespace dsh::compat {

namespace {

const nlohmann::json* findField(const nlohmann::json& obj, const char* key) noexcept {
  if (!obj.is_object()) return nullptr;
  auto it = obj.find(key);
  return (it != obj.end()) ? &(*it) : nullptr;
}

std::string firstStringField(const nlohmann::json& obj, std::initializer_list<const char*> keys) {
  if (!obj.is_object()) return {};
  for (const char* key : keys) {
    if (const auto* v = findField(obj, key); v && v->is_string() && !v->get_ref<const std::string&>().empty()) {
      return v->get<std::string>();
    }
  }
  return {};
}

std::optional<int64_t> int64Field(const nlohmann::json& obj, const char* key) noexcept {
  if (const auto* v = findField(obj, key); v && v->is_number_integer()) return v->get<int64_t>();
  return std::nullopt;
}

nlohmann::json serializeCanonicalEvent(const SessionEvent& ev) {
  if (ev.type == "tool/result" && !ev.packed_tool_content.empty()) {
    SessionEvent unpacked = ev;
    (void)SessionStore::restoreToolResultContentInPlace(unpacked);
    return SessionStore::serializeEvent(unpacked);
  }
  return SessionStore::serializeEvent(ev);
}

// 兼容 V4 顶层载荷（ev.data 直接携带 content/reasoning/isError）与嵌套 ev.data["message"] 两种形态
const nlohmann::json& unwrapMessageNode(const nlohmann::json& data) noexcept {
  if (const auto* m = findField(data, "message"); m && m->is_object()) return *m;
  return data;
}

std::string normalizeNewlines(std::string_view src) {
  std::string out;
  out.reserve(src.size());
  for (size_t i = 0; i < src.size(); ++i) {
    if (src[i] == '\r') {
      out.push_back('\n');
      if (i + 1 < src.size() && src[i + 1] == '\n') ++i;
    } else {
      out.push_back(src[i]);
    }
  }
  return out;
}

constexpr bool isAsciiSpace(char c) noexcept {
  return c == ' ' || c == '\t' || c == '\r' || c == '\n';
}

std::string_view trimLeftView(std::string_view sv) noexcept {
  while (!sv.empty() && isAsciiSpace(sv.front())) sv.remove_prefix(1);
  return sv;
}

std::string trimSpaces(std::string_view sv) {
  sv = trimLeftView(sv);
  while (!sv.empty() && isAsciiSpace(sv.back())) sv.remove_suffix(1);
  return std::string(sv);
}

bool isBlankLine(std::string_view line) noexcept {
  return std::all_of(line.begin(), line.end(), [](char c) { return c == ' ' || c == '\t'; });
}

template <typename Fn>
void forEachLine(std::string_view norm, Fn&& fn) {
  for (size_t pos = 0; pos <= norm.size();) {
    const size_t nl = norm.find('\n', pos);
    const std::string_view line =
        (nl == std::string::npos) ? norm.substr(pos) : norm.substr(pos, nl - pos);
    fn(line, pos == 0);
    if (nl == std::string::npos) break;
    pos = nl + 1;
  }
}

std::string trimBlankEdgeLines(std::string_view src) {
  const std::string norm = normalizeNewlines(src);
  size_t start = 0;
  while (start < norm.size()) {
    const size_t nl = norm.find('\n', start);
    const size_t line_end = (nl == std::string::npos) ? norm.size() : nl;
    if (!isBlankLine(std::string_view(norm).substr(start, line_end - start))) break;
    if (nl == std::string::npos) return {};
    start = nl + 1;
  }
  size_t end = norm.size();
  while (end > start) {
    const size_t prev_nl = norm.rfind('\n', end - 1);
    const size_t line_beg = (prev_nl == std::string::npos || prev_nl < start) ? start : prev_nl + 1;
    if (!isBlankLine(std::string_view(norm).substr(line_beg, end - line_beg))) break;
    if (prev_nl == std::string::npos || prev_nl < start) return {};
    end = prev_nl;
  }
  return norm.substr(start, end - start);
}

std::string stripLeadingSignatures(std::string text) {
  for (;;) {
    const std::string_view rest = trimLeftView(text);
    const size_t sb = static_cast<size_t>(rest.data() - text.data());
    if (!rest.starts_with("<signature>")) break;
    const size_t sc = text.find("</signature>", sb + 11);
    if (sc == std::string::npos) return {};
    text.erase(0, sc + 12);
  }
  return trimBlankEdgeLines(text);
}

std::string formatAttachmentLabelName(std::string_view raw_name) {
  std::string out;
  out.reserve(raw_name.size());
  bool prev_space = true;
  for (unsigned char c : raw_name) {
    if (isAsciiSpace(static_cast<char>(c))) {
      if (!prev_space) { out.push_back(' '); prev_space = true; }
    } else if (c == ']') {
      out.append("\\]");
      prev_space = false;
    } else {
      out.push_back(static_cast<char>(c));
      prev_space = false;
    }
  }
  while (!out.empty() && out.back() == ' ') out.pop_back();
  return out.empty() ? std::string("attachment") : out;
}

std::string formatAttachmentLabel(const nlohmann::json& block, bool is_image) {
  const auto* nested = findField(block, "attachment");
  const nlohmann::json& att = (nested && nested->is_object()) ? *nested : block;
  const std::string name = formatAttachmentLabelName(firstStringField(att, {"name", "fileName", "filename"}));
  const auto bytes = int64Field(att, "bytes");
  if (is_image) {
    const int64_t w = int64Field(att, "width").value_or(0);
    const int64_t h = int64Field(att, "height").value_or(0);
    if (w > 0 && h > 0 && bytes.value_or(0) > 0) {
      return "[Image: " + name + " (" + std::to_string(w) + "×" + std::to_string(h) + ", " +
             std::to_string(*bytes) + " bytes)]";
    }
    return "[Image: " + name + "]";
  }
  return bytes ? ("[File: " + name + " (" + std::to_string(*bytes) + " bytes)]") : ("[File: " + name + "]");
}

void appendJoined(std::string& dst, std::string_view part, std::string_view sep) {
  if (part.empty()) return;
  if (!dst.empty()) dst.append(sep);
  dst.append(part);
}

std::string extractVisibleContent(const nlohmann::json& content) {
  if (content.is_string()) return content.get<std::string>();
  if (!content.is_array()) return {};
  std::string out;
  for (const auto& blk : content) {
    if (!blk.is_object()) continue;
    const std::string bt = blk.value("type", std::string{});
    if (bt == "text") {
      if (const auto* t = findField(blk, "text"); t && t->is_string()) appendJoined(out, t->get_ref<const std::string&>(), "\n\n");
    } else if (bt == "image" || bt == "file") {
      appendJoined(out, formatAttachmentLabel(blk, bt == "image"), "\n\n");
    } else if (bt == "tool-result" || bt == "tool_result") {
      if (const auto* sub = findField(blk, "content")) appendJoined(out, extractVisibleContent(*sub), "\n\n");
    }
  }
  return out;
}

std::string extractReasoningContent(const nlohmann::json& data, const nlohmann::json& msg) {
  std::string out;
  if (const auto* arr = findField(msg, "content"); arr && arr->is_array()) {
    for (const auto& blk : *arr) {
      if (!blk.is_object()) continue;
      const std::string bt = blk.value("type", std::string{});
      if (bt == "reasoning" || bt == "thinking") appendJoined(out, firstStringField(blk, {"text", "thinking", "reasoning"}), "\n");
    }
  }
  if (out.empty()) appendJoined(out, firstStringField(msg, {"reasoning", "thinking"}), "\n");
  if (out.empty() && &data != &msg) appendJoined(out, firstStringField(data, {"reasoning", "thinking"}), "\n");
  return stripLeadingSignatures(std::move(out));
}

bool hasToolCallBlock(const nlohmann::json& msg) {
  const auto* arr = findField(msg, "content");
  if (!arr || !arr->is_array()) return false;
  for (const auto& blk : *arr) {
    if (!blk.is_object()) continue;
    const std::string bt = blk.value("type", std::string{});
    if (bt == "tool-call" || bt == "tool_use" || bt == "toolCall") return true;
  }
  return false;
}

void extractStreamText(const nlohmann::json& stream, std::string& out_reasoning, std::string& out_text) {
  if (!stream.is_array()) return;
  for (const auto& rec : stream) {
    if (!rec.is_object()) continue;
    const std::string rtype = rec.value("type", std::string{});
    if (rtype == "text-chunks" || rtype == "reasoning-chunks") {
      const auto* texts = findField(rec, "texts");
      if (!texts || !texts->is_array()) continue;
      std::string& dst = (rtype == "reasoning-chunks") ? out_reasoning : out_text;
      for (const auto& s : *texts) {
        if (s.is_string()) dst.append(s.get_ref<const std::string&>());
      }
    } else if (rtype == "chunk") {
      const auto* ch = findField(rec, "chunk");
      if (!ch || !ch->is_object()) continue;
      const std::string ct = ch->value("type", std::string{});
      if (const auto* t = (ct == "text-delta" || ct == "reasoning-delta") ? findField(*ch, "text") : nullptr;
          t && t->is_string()) {
        ((ct == "reasoning-delta") ? out_reasoning : out_text).append(t->get_ref<const std::string&>());
      }
    }
  }
}

std::string extractUsageDump(const nlohmann::json& data) {
  if (const auto* u = findField(data, "usage"); u && u->is_object()) return u->dump();
  if (const auto* arr = findField(data, "stream"); arr && arr->is_array()) {
    for (auto it = arr->rbegin(); it != arr->rend(); ++it) {
      if (!it->is_object() || it->value("type", std::string{}) != "chunk") continue;
      const auto* ch = findField(*it, "chunk");
      if (!ch || !ch->is_object() || ch->value("type", std::string{}) != "usage") continue;
      if (const auto* u = findField(*ch, "usage"); u && u->is_object()) return u->dump();
    }
  }
  return {};
}

// 过滤非人类内部注入消息（如 runtime-context / skill-catalog / system-reminder / compact-checkpoint 等）
bool isHumanUserMessage(const SessionEvent& ev, const nlohmann::json& msg, std::string_view visible_text) {
  if (std::holds_alternative<SurfaceReplace>(ev.surface_op)) return false;
  const auto* src = findField(msg, "source");
  if (!src || !src->is_object()) src = findField(ev.data, "source");
  if (src && src->is_object()) {
    if (const auto* k = findField(*src, "kind"); k && k->is_string()) {
      const std::string& kind = k->get_ref<const std::string&>();
      if (kind != "user" && kind != "steering" && kind != "im") return false;
    }
  }
  const std::string_view tv = trimLeftView(visible_text);
  return !tv.starts_with("<system-reminder>") && !tv.starts_with("<runtime-context>") &&
         !tv.starts_with("<skill-catalog>") && !tv.starts_with("<context-") &&
         !tv.starts_with("Time sampled while preparing turn ");
}

std::string makeFencedBlock(std::string_view text, std::string_view language = {}, bool trim_trailing = true) {
  std::string content = normalizeNewlines(text);
  if (trim_trailing) {
    while (!content.empty() && content.back() == '\n') content.pop_back();
  }
  size_t max_run = 0;
  size_t cur = 0;
  for (char c : content) {
    cur = (c == '`') ? (cur + 1) : 0;
    max_run = std::max(max_run, cur);
  }
  const std::string fence(std::max<size_t>(3, max_run + 1), '`');
  std::string out;
  out.reserve(fence.size() * 2 + language.size() + content.size() + 3);
  out.append(fence).append(language).push_back('\n');
  out.append(content).push_back('\n');
  out.append(fence);
  return out;
}

std::string formatPrettyJsonArguments(const std::string& raw) {
  try {
    return nlohmann::json::parse(raw).dump(2);
  } catch (...) {
    return raw;
  }
}

struct FenceMarker {
  char ch = '`';
  size_t len = 0;
};

FenceMarker scanFencePrefix(std::string_view line, size_t& end_pos) noexcept {
  size_t i = 0;
  while (i < line.size() && i < 3 && line[i] == ' ') ++i;
  if (i >= line.size() || (line[i] != '`' && line[i] != '~')) return {};
  const char ch = line[i];
  size_t len = 0;
  while (i + len < line.size() && line[i + len] == ch) ++len;
  end_pos = i + len;
  return FenceMarker{ch, len};
}

std::optional<FenceMarker> parseOpeningFence(std::string_view line) {
  size_t end_pos = 0;
  const FenceMarker m = scanFencePrefix(line, end_pos);
  if (m.len < 3 || (m.ch == '`' && line.substr(end_pos).find('`') != std::string_view::npos)) return std::nullopt;
  return m;
}

bool isClosingFence(std::string_view line, const FenceMarker& fence) {
  size_t end_pos = 0;
  const FenceMarker m = scanFencePrefix(line, end_pos);
  return m.ch == fence.ch && m.len >= fence.len && isBlankLine(line.substr(end_pos));
}

bool startsWithTagToken(std::string_view s, std::string_view tag) noexcept {
  if (s.size() < tag.size()) return false;
  for (size_t i = 0; i < tag.size(); ++i) {
    if (((s[i] >= 'A' && s[i] <= 'Z') ? static_cast<char>(s[i] - 'A' + 'a') : s[i]) != tag[i]) return false;
  }
  return s.size() == tag.size() || s[tag.size()] == ' ' || s[tag.size()] == '\t' ||
         s[tag.size()] == '>' || s[tag.size()] == '/';
}

std::string escapeDetailsWrapperTags(std::string_view line) {
  std::string out;
  out.reserve(line.size());
  for (size_t i = 0; i < line.size(); ++i) {
    if (line[i] == '<') {
      std::string_view rest = line.substr(i + 1);
      if (!rest.empty() && rest.front() == '/') rest.remove_prefix(1);
      if (startsWithTagToken(rest, "details") || startsWithTagToken(rest, "summary")) {
        out.append("&lt;");
        continue;
      }
    }
    out.push_back(line[i]);
  }
  return out;
}

// Markdown 正文消毒状态机：
// 逐行维护围栏代码块（```/~~~）与缩进代码块（4 空格/Tab）状态；
// 代码态原样透传，普通正文态按需转义 <details>/<summary>，末尾若围栏未闭合则自动补齐闭合围栏。
std::string sanitizeMarkdownBody(std::string_view markdown, bool escape_wrappers) {
  const std::string norm = normalizeNewlines(markdown);
  std::optional<FenceMarker> open_fence;
  bool indented = false;
  std::string out;
  out.reserve(norm.size() + 16);

  forEachLine(norm, [&](std::string_view line, bool first) {
    if (!first) out.push_back('\n');
    bool is_code = false;
    if (open_fence.has_value()) {
      is_code = true;
      if (isClosingFence(line, *open_fence)) open_fence.reset();
    } else if (auto opened = parseOpeningFence(line)) {
      open_fence = opened;
      indented = false;
      is_code = true;
    } else if (line.starts_with("    ") || line.starts_with("\t")) {
      indented = true;
      is_code = true;
    } else {
      const bool blank = isBlankLine(line);
      is_code = indented && blank;
      if (!blank) indented = false;
    }
    out.append((escape_wrappers && !is_code) ? escapeDetailsWrapperTags(line) : std::string(line));
  });

  if (open_fence.has_value()) {
    while (!out.empty() && out.back() == '\n') out.pop_back();
    out.push_back('\n');
    out.append(open_fence->len, open_fence->ch);
  }
  return out;
}

std::string quoteMarkdownText(std::string_view text) {
  std::string norm = normalizeNewlines(text);
  while (!norm.empty() && norm.back() == '\n') norm.pop_back();
  std::string out;
  out.reserve(norm.size() + 16);
  forEachLine(norm, [&](std::string_view line, bool first) {
    if (!first) out.push_back('\n');
    if (line.empty()) out.push_back('>');
    else out.append("> ").append(line);
  });
  return out;
}

struct MdToolResult {
  std::string text;
  bool is_error = false;
  std::string reason;
};

struct MdSegment {
  enum class Kind : uint8_t { User, Assistant, Tool };
  Kind kind = Kind::User;
  std::string text;
  std::string reasoning;
  std::string usage_json;
  bool has_tool_calls = false;
  bool is_attempt = false;
  std::string tool_name;
  std::string tool_args;
  std::optional<MdToolResult> tool_result;
};

struct MdTurn {
  std::vector<MdSegment> segments;
  std::unordered_map<std::string, size_t> tool_call_index;
};

std::string renderFoldedEntry(const MdSegment& seg, const SessionExportOptions& opts) {
  if (seg.kind == MdSegment::Kind::Assistant) {
    std::string body = seg.is_attempt ? "**Assistant (attempt)**" : "**Assistant**";
    if (opts.include_thinking && !seg.reasoning.empty()) {
      body.append("\n\n*Thinking*\n\n").append(sanitizeMarkdownBody(seg.reasoning, true));
    }
    if (const std::string cleaned = trimBlankEdgeLines(seg.text); !cleaned.empty()) {
      body.append("\n\n").append(sanitizeMarkdownBody(cleaned, true));
    }
    return body;
  }

  std::string out = "**Tool: `" + escapeDetailsWrapperTags(seg.tool_name) + "`**\n\n";
  out.append(seg.tool_args.empty() ? std::string("(no arguments)")
                                   : makeFencedBlock(formatPrettyJsonArguments(seg.tool_args), "json"));
  const bool is_err = seg.tool_result.has_value() && seg.tool_result->is_error;
  out.append(is_err ? "\n\n**Result (error)**\n\n" : "\n\n**Result**\n\n");
  if (!seg.tool_result.has_value()) {
    out.append("(no result recorded)");
  } else if (!seg.tool_result->reason.empty()) {
    out.append("Error: ").append(escapeDetailsWrapperTags(seg.tool_result->reason));
    if (!seg.tool_result->text.empty()) out.append("\n\n").append(makeFencedBlock(seg.tool_result->text));
  } else {
    out.append(seg.tool_result->text.empty() ? std::string("(no output)") : makeFencedBlock(seg.tool_result->text));
  }
  return out;
}

std::string renderCollapsibleGroup(const std::vector<const MdSegment*>& pending,
                                   const SessionExportOptions& opts) {
  const std::string summary = pending.size() == 1
                                  ? std::string("1 previous message")
                                  : (std::to_string(pending.size()) + " previous messages");
  std::string out = "<details><summary>" + summary + "</summary>\n\n";
  for (size_t i = 0; i < pending.size(); ++i) {
    if (i > 0) out.append("\n\n");
    out.append(renderFoldedEntry(*pending[i], opts));
  }
  return out.append("\n\n</details>");
}

// 会话事件流 -> Markdown 轮次归并状态机：
// 1) 依据 turn/start 与 turn/end 切分对话轮次（未显式开启时惰性建轮）；
// 2) 通过 call_id 索引将 tool/result 回填至同轮对应 tool/call（未命中则落为孤立工具段）；
// 3) 渲染阶段将每轮末尾“非工具纯正文回复”直接展示，将其前连续的中间尝试/工具/回复折叠为 <details>。
std::string exportSessionMarkdown(const SessionHeader& header,
                                  const std::vector<SessionEvent>& events,
                                  const SessionExportOptions& opts) {
  std::string title;
  std::string fallback_title;
  for (auto it = events.rbegin(); it != events.rend(); ++it) {
    if (it->type != "session/title") continue;
    if (const auto* t = findField(it->data, "title"); t && t->is_string()) {
      std::string cand = trimSpaces(normalizeNewlines(t->get_ref<const std::string&>()));
      std::replace(cand.begin(), cand.end(), '\n', ' ');
      if (cand.empty()) continue;
      const std::string sk = (it->data.is_object() && it->data.contains("source") && it->data["source"].is_object())
                                 ? it->data["source"].value("kind", std::string{})
                                 : std::string{};
      if (sk == "fallback") {
        if (fallback_title.empty()) fallback_title = std::move(cand);
      } else {
        title = std::move(cand);
        break;
      }
    }
  }
  if (title.empty()) title = std::move(fallback_title);
  if (title.empty()) title = header.id.empty() ? std::string("Untitled Session") : ("Session " + header.id);

  std::vector<MdTurn> turns;
  MdTurn* current = nullptr;
  auto beginTurn = [&]() -> MdTurn& { turns.emplace_back(); current = &turns.back(); return *current; };
  auto activeTurn = [&]() -> MdTurn& { return current ? *current : beginTurn(); };

  for (const auto& ev : events) {
    if (ev.type == "turn/start") {
      beginTurn();
    } else if (ev.type == "turn/end") {
      current = nullptr;
    } else if (ev.type == "user/message" && ev.data.is_object()) {
      const auto& msg = unwrapMessageNode(ev.data);
      const auto* c = findField(msg, "content");
      const std::string text = c ? extractVisibleContent(*c) : std::string{};
      if (trimSpaces(text).empty() || !isHumanUserMessage(ev, msg, text)) continue;
      activeTurn().segments.push_back(MdSegment{.kind = MdSegment::Kind::User, .text = text});
    } else if ((ev.type == "assistant/message" || ev.type == "assistant/attempt") && ev.data.is_object()) {
      const bool is_attempt = (ev.type == "assistant/attempt");
      if (!is_attempt && std::holds_alternative<SurfaceReplace>(ev.surface_op)) continue;
      const auto& msg = unwrapMessageNode(ev.data);
      const auto* c = findField(msg, "content");
      std::string text = c ? extractVisibleContent(*c) : std::string{};
      if (!is_attempt && text.empty()) text = firstStringField(msg, {"text"});
      std::string reasoning = opts.include_thinking ? extractReasoningContent(ev.data, msg) : std::string{};
      if (is_attempt && text.empty() && reasoning.empty()) {
        if (const auto* st = findField(ev.data, "stream")) {
          std::string s_reason;
          std::string s_text;
          extractStreamText(*st, s_reason, s_text);
          text = std::move(s_text);
          if (opts.include_thinking) reasoning = stripLeadingSignatures(std::move(s_reason));
        }
      }
      if (trimBlankEdgeLines(text).empty() && reasoning.empty()) continue;
      activeTurn().segments.push_back(MdSegment{
          .kind = MdSegment::Kind::Assistant,
          .text = std::move(text),
          .reasoning = std::move(reasoning),
          .usage_json = opts.include_usage ? extractUsageDump(ev.data) : std::string{},
          .has_tool_calls = !is_attempt && hasToolCallBlock(msg),
          .is_attempt = is_attempt,
      });
    } else if (opts.include_tool_calls && ev.type == "tool/call" && ev.data.is_object()) {
      auto& turn = activeTurn();
      MdSegment seg{.kind = MdSegment::Kind::Tool, .tool_name = firstStringField(ev.data, {"name", "toolName"})};
      if (seg.tool_name.empty()) seg.tool_name = "tool";
      if (const auto* args = findField(ev.data, "arguments")) {
        seg.tool_args = args->is_string() ? args->get<std::string>() : args->dump();
      }
      const std::string call_id = firstStringField(ev.data, {"callId", "toolCallId", "id"});
      const size_t idx = turn.segments.size();
      turn.segments.push_back(std::move(seg));
      if (!call_id.empty()) turn.tool_call_index[call_id] = idx;
    } else if (opts.include_tool_calls && ev.type == "tool/result" && ev.data.is_object()) {
      if (std::holds_alternative<SurfaceReplace>(ev.surface_op)) continue;
      const auto& msg = unwrapMessageNode(ev.data);
      std::string call_id = firstStringField(msg, {"toolCallId", "callId"});
      if (call_id.empty()) {
        if (const auto* src = findField(msg, "source")) call_id = firstStringField(*src, {"callId", "toolCallId"});
      }
      if (call_id.empty()) call_id = firstStringField(ev.data, {"toolCallId", "callId"});

      std::string result_text;
      if (!ev.packed_tool_content.empty()) result_text = extractVisibleContent(SessionStore::unpackToolResultContent(ev));
      else if (const auto* mc = findField(msg, "content")) result_text = extractVisibleContent(*mc);
      else if (const auto* dc = findField(ev.data, "content")) result_text = extractVisibleContent(*dc);

      bool is_error = msg.value("isError", false) || ev.data.value("isError", false);
      std::string reason;
      if (const auto* err = findField(ev.data, "error"); err && err->is_object()) {
        is_error = true;
        reason = firstStringField(*err, {"reason", "message"});
      }

      auto& turn = activeTurn();
      auto it = call_id.empty() ? turn.tool_call_index.end() : turn.tool_call_index.find(call_id);
      size_t idx = (it != turn.tool_call_index.end() && it->second < turn.segments.size()) ? it->second : turn.segments.size();
      if (idx == turn.segments.size()) {
        MdSegment orphan{.kind = MdSegment::Kind::Tool, .tool_name = firstStringField(msg, {"toolName", "name"})};
        if (orphan.tool_name.empty()) orphan.tool_name = "unknown";
        turn.segments.push_back(std::move(orphan));
        if (!call_id.empty()) turn.tool_call_index[call_id] = idx;
      }
      turn.segments[idx].tool_result = MdToolResult{std::move(result_text), is_error, std::move(reason)};
    }
  }

  std::vector<std::string> sections;
  std::string head = "# " + title;
  if ((header.cwd && !header.cwd->empty()) || (header.agent_preset && !header.agent_preset->empty())) {
    head.push_back('\n');
    if (header.cwd && !header.cwd->empty()) head.append("\n- **Workspace**: `" + *header.cwd + "`");
    if (header.agent_preset && !header.agent_preset->empty()) head.append("\n- **Preset**: `" + *header.agent_preset + "`");
  }
  sections.push_back(std::move(head));

  for (const auto& turn : turns) {
    if (turn.segments.empty()) continue;
    const auto* last = &turn.segments.back();
    const MdSegment* final_reply =
        (last->kind == MdSegment::Kind::Assistant && !last->is_attempt && !last->has_tool_calls &&
         !trimBlankEdgeLines(last->text).empty())
            ? last
            : nullptr;
    const size_t end = final_reply ? (turn.segments.size() - 1) : turn.segments.size();
    std::vector<const MdSegment*> pending;
    auto flushPending = [&]() {
      if (!pending.empty()) { sections.push_back(renderCollapsibleGroup(pending, opts)); pending.clear(); }
    };
    for (size_t i = 0; i < end; ++i) {
      const auto& seg = turn.segments[i];
      if (seg.kind == MdSegment::Kind::User) {
        flushPending();
        sections.push_back(quoteMarkdownText(seg.text));
      } else {
        pending.push_back(&seg);
      }
    }
    flushPending();
    if (final_reply) {
      if (opts.include_thinking && !final_reply->reasoning.empty()) {
        sections.push_back("<details><summary>Thinking</summary>\n\n" +
                           sanitizeMarkdownBody(final_reply->reasoning, true) + "\n\n</details>");
      }
      sections.push_back(sanitizeMarkdownBody(trimBlankEdgeLines(final_reply->text), false));
      if (opts.include_usage && !final_reply->usage_json.empty()) {
        sections.push_back("> Usage: `" + final_reply->usage_json + "`");
      }
    }
  }

  std::string out;
  for (size_t i = 0; i < sections.size(); ++i) {
    if (i > 0) out.append("\n\n");
    out.append(sections[i]);
  }
  while (!out.empty() && (out.back() == '\n' || out.back() == ' ')) out.pop_back();
  out.push_back('\n');
  return out;
}

}  // namespace

std::string exportSessionLog(const SessionHeader& header,
                             const std::vector<SessionEvent>& events,
                             SessionExportFormat format,
                             const SessionExportOptions& opts) {
  auto shouldIncludeEvent = [&](const SessionEvent& ev) {
    return opts.include_tool_calls || (ev.type != "tool/call" && ev.type != "tool/result");
  };
  if (format == SessionExportFormat::Jsonl) {
    std::ostringstream oss;
    oss << SessionStore::serializeHeader(header).dump() << '\n';
    for (const auto& ev : events) {
      if (shouldIncludeEvent(ev)) oss << serializeCanonicalEvent(ev).dump() << '\n';
    }
    return oss.str();
  }
  if (format == SessionExportFormat::Json) {
    nlohmann::json evs = nlohmann::json::array();
    for (const auto& ev : events) {
      if (shouldIncludeEvent(ev)) evs.push_back(serializeCanonicalEvent(ev));
    }
    nlohmann::json doc = {
        {"version", header.version},
        {"sessionId", header.id},
        {"createdAt", header.created_at_ms},
        {"cwd", header.cwd.value_or("")},
        {"header", SessionStore::serializeHeader(header)},
        {"events", std::move(evs)},
    };
    return doc.dump(2) + "\n";
  }
  return exportSessionMarkdown(header, events, opts);
}

}  // namespace dsh::compat
