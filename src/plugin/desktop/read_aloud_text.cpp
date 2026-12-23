#include "plugin/desktop/read_aloud_internal.h"

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace dsh::plugin {

namespace read_aloud_detail {

namespace {

constexpr int kTargetSegmentMs = 30'000;        // 单段目标朗读时长约 30s
constexpr size_t kMaxSegmentUtf16Units = 5000;  // 单段上限 5000 UTF-16 码元（对应服务端 10000 计费单位）
constexpr size_t kClauseUnitCap = 100;          // 无停顿长句切片上限
constexpr size_t kInlineMathLimit = 20;         // 行内公式 <= 20 字符按字面朗读，超出跳过

std::string trimAscii(std::string_view s) {
  size_t b = 0, e = s.size();
  while (b < e && (s[b] == ' ' || s[b] == '\t' || s[b] == '\r' || s[b] == '\n')) ++b;
  while (e > b && (s[e - 1] == ' ' || s[e - 1] == '\t' || s[e - 1] == '\r' || s[e - 1] == '\n')) --e;
  return std::string(s.substr(b, e - b));
}

bool isAsciiPunct(char c) noexcept {
  const unsigned char u = static_cast<unsigned char>(c);
  return (u >= 0x21 && u <= 0x2F) || (u >= 0x3A && u <= 0x40) || (u >= 0x5B && u <= 0x60) || (u >= 0x7B && u <= 0x7E);
}

bool isTableDelimiterLine(std::string_view line) {
  const std::string s = trimAscii(line);
  return !s.empty() && s.find('-') != std::string::npos && s.find('|') != std::string::npos &&
         std::all_of(s.begin(), s.end(), [](char c) { return c == '|' || c == '-' || c == ':' || c == ' ' || c == '\t'; });
}

bool isThematicBreakLine(std::string_view line) {
  const std::string s = trimAscii(line);
  char mark = 0;
  size_t count = 0;
  for (char c : s) {
    if (c == ' ' || c == '\t') continue;
    if ((c != '-' && c != '*' && c != '_') || (mark && c != mark)) return false;
    mark = c;
    ++count;
  }
  return count >= 3;
}

bool isFootnoteOrLinkDefLine(std::string_view line) {
  size_t i = 0;
  while (i < line.size() && i < 3 && line[i] == ' ') ++i;
  if (i >= line.size() || line[i] != '[') return false;
  const size_t close = line.find("]:", i + 1);
  return close != std::string_view::npos && close > i + 1;
}

// 判定应整行跳过的纯 HTML 块行（注释/声明、纯闭合标签或块级标签行），不误删含内联标签的正文行
bool isHtmlBlockLine(std::string_view trimmed) {
  if (trimmed.size() < 3 || trimmed.front() != '<' || trimmed.back() != '>') return false;
  if (trimmed[1] == '!') {
    if (trimmed.starts_with("<!--")) {
      const size_t close = trimmed.find("-->", 4);
      return close != std::string_view::npos && close + 3 == trimmed.size();
    }
    return trimmed.find('>', 2) == trimmed.size() - 1;
  }
  if (trimmed[1] == '/') {
    return trimmed.size() >= 4 && std::isalpha(static_cast<unsigned char>(trimmed[2])) &&
           trimmed.find('>', 2) == trimmed.size() - 1;
  }
  if (!std::isalpha(static_cast<unsigned char>(trimmed[1]))) return false;
  size_t name_end = 1;
  while (name_end < trimmed.size() &&
         (std::isalnum(static_cast<unsigned char>(trimmed[name_end])) || trimmed[name_end] == '-')) {
    ++name_end;
  }
  if (name_end >= trimmed.size()) return false;
  const char delim = trimmed[name_end];
  if (delim != '>' && delim != '/' && delim != ' ' && delim != '\t') return false;

  std::string tag;
  tag.reserve(name_end - 1);
  for (size_t i = 1; i < name_end; ++i) {
    tag.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(trimmed[i]))));
  }
  static constexpr std::string_view kBlockTags[] = {
      "address","article","aside","base","basefont","blockquote","body","caption","center","col","colgroup",
      "dd","details","dialog","dir","div","dl","dt","fieldset","figcaption","figure","footer","form","frame",
      "frameset","h1","h2","h3","h4","h5","h6","head","header","hr","html","iframe","legend","li","link",
      "main","menu","menuitem","nav","noframes","noscript","ol","optgroup","option","p","param","pre",
      "script","search","section","style","summary","svg","table","tbody","td","template","textarea","tfoot",
      "th","thead","title","tr","track","ul",
  };
  return std::any_of(std::begin(kBlockTags), std::end(kBlockTags), [&](std::string_view bt) { return bt == tag; });
}

inline bool isUtf8Cont(char ch) noexcept {
  return (static_cast<unsigned char>(ch) & 0xC0u) == 0x80u;
}

// 解码单个 UTF-8 码点并校验续字节（(b & 0xC0) == 0x80），非法序列回退 U+FFFD
uint32_t decodeNextUtf8(std::string_view s, size_t pos, size_t& byte_len) noexcept {
  const unsigned char c0 = static_cast<unsigned char>(s[pos]);
  byte_len = 1;
  if (c0 < 0x80u) return c0;
  if ((c0 & 0xE0u) == 0xC0u && pos + 1 < s.size() && isUtf8Cont(s[pos + 1])) {
    const uint32_t cp = ((c0 & 0x1Fu) << 6) | (static_cast<unsigned char>(s[pos + 1]) & 0x3Fu);
    if (cp >= 0x80u) { byte_len = 2; return cp; }
  } else if ((c0 & 0xF0u) == 0xE0u && pos + 2 < s.size() && isUtf8Cont(s[pos + 1]) && isUtf8Cont(s[pos + 2])) {
    const uint32_t cp = ((c0 & 0x0Fu) << 12) | ((static_cast<unsigned char>(s[pos + 1]) & 0x3Fu) << 6) |
                        (static_cast<unsigned char>(s[pos + 2]) & 0x3Fu);
    if (cp >= 0x800u && !(cp >= 0xD800u && cp <= 0xDFFFu)) { byte_len = 3; return cp; }
  } else if ((c0 & 0xF8u) == 0xF0u && pos + 3 < s.size() &&
             isUtf8Cont(s[pos + 1]) && isUtf8Cont(s[pos + 2]) && isUtf8Cont(s[pos + 3])) {
    const uint32_t cp = ((c0 & 0x07u) << 18) | ((static_cast<unsigned char>(s[pos + 1]) & 0x3Fu) << 12) |
                        ((static_cast<unsigned char>(s[pos + 2]) & 0x3Fu) << 6) |
                        (static_cast<unsigned char>(s[pos + 3]) & 0x3Fu);
    if (cp >= 0x10000u && cp <= 0x10FFFFu) { byte_len = 4; return cp; }
  }
  return 0xFFFDu;
}

size_t utf16UnitCount(std::string_view s) noexcept {
  size_t units = 0;
  for (size_t i = 0; i < s.size();) {
    size_t len = 1;
    const uint32_t cp = decodeNextUtf8(s, i, len);
    units += (cp > 0xFFFFu ? 2u : 1u);
    i += len;
  }
  return units;
}

// 从 '(' 起按平衡括号扫描 URL 结束位置（跳过转义字符），失败返回 npos
size_t findBalancedParenEnd(std::string_view text, size_t open_paren) noexcept {
  int depth = 1;
  size_t p = open_paren + 1;
  while (p < text.size() && depth > 0) {
    if (text[p] == '\\' && p + 1 < text.size()) { p += 2; continue; }
    if (text[p] == '(') ++depth;
    else if (text[p] == ')') --depth;
    ++p;
  }
  return (depth == 0) ? p : std::string_view::npos;
}

// 清洗单段行内 Markdown：保留正文/行内代码/链接文字/<=20 UTF-16 码元短公式，移除图片/HTML/脚注/长公式
std::string cleanInlineMarkdown(std::string_view text) {
  std::string out;
  out.reserve(text.size());
  const size_t n = text.size();

  for (size_t i = 0; i < n;) {
    // 1) 反斜杠转义标点
    if (text[i] == '\\' && i + 1 < n && isAsciiPunct(text[i + 1])) {
      out.push_back(text[i + 1]);
      i += 2;
      continue;
    }

    // 2) 行内代码 `...`：原样保留内容，不解析其中的公式与标签
    if (text[i] == '`') {
      size_t ticks = 0;
      while (i + ticks < n && text[i + ticks] == '`') ++ticks;
      size_t close = std::string_view::npos;
      for (size_t search = i + ticks; search < n;) {
        size_t pos = text.find('`', search);
        if (pos == std::string_view::npos) break;
        size_t run = 0;
        while (pos + run < n && text[pos + run] == '`') ++run;
        if (run == ticks) { close = pos; break; }
        search = pos + run;
      }
      if (close != std::string_view::npos) {
        std::string_view inner = text.substr(i + ticks, close - (i + ticks));
        if (inner.size() >= 2 && inner.front() == ' ' && inner.back() == ' ') inner = inner.substr(1, inner.size() - 2);
        out.append(inner);
        i = close + ticks;
      } else {
        out.append(ticks, '`');
        i += ticks;
      }
      continue;
    }

    // 3) 块级公式 $$...$$ 或行内公式 $...$（遵循 Pandoc 规则，防止 $100 金额误判）
    if (text[i] == '$') {
      if (i + 1 < n && text[i + 1] == '$') {
        if (size_t close = text.find("$$", i + 2); close != std::string_view::npos) { i = close + 2; continue; }
      } else if (i + 1 < n && !std::isspace(static_cast<unsigned char>(text[i + 1]))) {
        size_t close = std::string_view::npos;
        for (size_t pos = i + 1; pos < n; ++pos) {
          if (text[pos] == '\\' && pos + 1 < n) { ++pos; continue; }
          if (text[pos] == '$' && !std::isspace(static_cast<unsigned char>(text[pos - 1])) &&
              (pos + 1 >= n || !std::isdigit(static_cast<unsigned char>(text[pos + 1])))) {
            close = pos;
            break;
          }
        }
        if (close != std::string_view::npos) {
          std::string_view inner = text.substr(i + 1, close - (i + 1));
          if (utf16UnitCount(inner) <= kInlineMathLimit) out.append(inner);
          i = close + 1;
          continue;
        }
      }
    }

    // 4) HTML 注释与内联标签
    if (text[i] == '<') {
      if (text.substr(i).starts_with("<!--")) {
        if (size_t end = text.find("-->", i + 4); end != std::string_view::npos) { i = end + 3; continue; }
      } else if (i + 1 < n && (std::isalpha(static_cast<unsigned char>(text[i + 1])) || text[i + 1] == '/')) {
        size_t end = text.find('>', i + 1);
        if (end != std::string_view::npos && text.substr(i + 1, end - i - 1).find('<') == std::string_view::npos) {
          i = end + 1;
          continue;
        }
      }
    }

    // 5) 图片 ![alt](url)（支持平衡括号）或 ![alt][ref]：整段省略
    if (text[i] == '!' && i + 1 < n && text[i + 1] == '[') {
      size_t rb = text.find(']', i + 2);
      if (rb != std::string_view::npos && rb + 1 < n) {
        if (text[rb + 1] == '(') {
          if (size_t end = findBalancedParenEnd(text, rb + 1); end != std::string_view::npos) { i = end; continue; }
        } else if (text[rb + 1] == '[') {
          if (size_t end = text.find(']', rb + 2); end != std::string_view::npos) { i = end + 1; continue; }
        }
      }
    }

    // 6) 脚注引用 [^id] 与 Markdown 链接 [label](url) / [label][ref]
    if (text[i] == '[') {
      if (i + 1 < n && text[i + 1] == '^') {
        if (size_t rb = text.find(']', i + 2); rb != std::string_view::npos) { i = rb + 1; continue; }
      }
      size_t rb = text.find(']', i + 1);
      if (rb != std::string_view::npos && rb + 1 < n) {
        if (text[rb + 1] == '(') {
          if (size_t end = findBalancedParenEnd(text, rb + 1); end != std::string_view::npos) {
            out.append(cleanInlineMarkdown(text.substr(i + 1, rb - (i + 1))));
            i = end;
            continue;
          }
        } else if (text[rb + 1] == '[') {
          if (size_t rb2 = text.find(']', rb + 2); rb2 != std::string_view::npos) {
            out.append(cleanInlineMarkdown(text.substr(i + 1, rb - (i + 1))));
            i = rb2 + 1;
            continue;
          }
        }
      }
    }

    // 7) 强调与删除线标记（** / __ / ~~ / * / 边界 _）
    if (i + 1 < n && ((text[i] == '*' && text[i + 1] == '*') ||
                      (text[i] == '_' && text[i + 1] == '_') ||
                      (text[i] == '~' && text[i + 1] == '~'))) { i += 2; continue; }
    if (text[i] == '*') { ++i; continue; }
    if (text[i] == '_') {
      const bool prev_al = (i > 0) && std::isalnum(static_cast<unsigned char>(text[i - 1]));
      const bool next_al = (i + 1 < n) && std::isalnum(static_cast<unsigned char>(text[i + 1]));
      if (!prev_al || !next_al) { ++i; continue; }
    }

    out.push_back(text[i++]);
  }
  return out;
}

// ---- UTF-8 码点解码与 30s 朗读时长估算 ----

struct DecodedCp { uint32_t cp = 0; size_t byte_offset = 0, byte_len = 1, utf16_len = 1; };

std::vector<DecodedCp> decodeUtf8CodePoints(std::string_view text) {
  std::vector<DecodedCp> cps;
  cps.reserve(text.size());
  for (size_t i = 0; i < text.size();) {
    size_t len = 1;
    const uint32_t cp = decodeNextUtf8(text, i, len);
    cps.push_back({cp, i, len, cp > 0xFFFFu ? 2u : 1u});
    i += len;
  }
  return cps;
}

bool isIdeographicCp(uint32_t cp) noexcept {
  return (cp >= 0x2E80u && cp <= 0x9FFFu) || (cp >= 0xAC00u && cp <= 0xD7AFu) ||
         (cp >= 0xF900u && cp <= 0xFAFFu) || (cp >= 0x20000u && cp <= 0x3FFFFu);
}
bool isDigitCp(uint32_t cp) noexcept { return (cp >= '0' && cp <= '9') || (cp >= 0xFF10u && cp <= 0xFF19u); }
bool isAsciiAlnumCp(uint32_t cp) noexcept {
  return (cp >= '0' && cp <= '9') || (cp >= 'A' && cp <= 'Z') || (cp >= 'a' && cp <= 'z');
}
bool isStrongMarkCp(uint32_t cp) noexcept {
  return cp == 0x3002u || cp == 0xFF01u || cp == 0xFF1Fu || cp == 0xFF1Bu ||
         cp == '.' || cp == '!' || cp == '?' || cp == ';' || cp == '\n';
}
bool isWeakMarkCp(uint32_t cp) noexcept { return cp == 0xFF0Cu || cp == ','; }
bool isReadableCp(uint32_t cp) noexcept {
  return isAsciiAlnumCp(cp) || isDigitCp(cp) || isIdeographicCp(cp) || (cp >= 0x00C0u && cp <= 0x02AFu) ||
         (cp >= 0x0370u && cp <= 0x052Fu) || (cp >= 0x0590u && cp <= 0x06FFu) || (cp >= 0xFF21u && cp <= 0xFF5Au);
}
bool pausesAtCp(uint32_t cp, std::optional<uint32_t> next_cp) noexcept {
  return (isStrongMarkCp(cp) || isWeakMarkCp(cp)) &&
         (cp == '\n' || cp > 0x7Fu || !next_cp.has_value() || !isAsciiAlnumCp(*next_cp));
}
int weightMsCp(uint32_t cp, std::optional<uint32_t> next_cp) noexcept {
  if (isReadableCp(cp)) return (isIdeographicCp(cp) || isDigitCp(cp)) ? 200 : 70;
  if (cp == 0x3001u || cp == 0xFF1Au) return 150;
  return pausesAtCp(cp, next_cp) ? (isStrongMarkCp(cp) ? 300 : 150) : 0;
}

enum class UnitTail : uint8_t { Strong, Weak, Hard };
struct SpeechUnit {
  size_t byte_start = 0, byte_end = 0, utf16_len = 0;
  int ms = 0;
  UnitTail tail = UnitTail::Hard;
  bool readable = false;
};

}  // namespace

std::string normalizeVoice(std::string_view raw) { return (raw == "tide") ? "tide" : "stella"; }

// 将助手回复 Markdown 清洗为适合朗读的纯文本（每块一行，无可读内容返回空串）
std::string extractSpeechText(std::string_view markdown) {
  std::vector<std::string_view> lines;
  for (size_t pos = 0; pos <= markdown.size();) {
    size_t nl = markdown.find('\n', pos);
    std::string_view line = (nl == std::string_view::npos) ? markdown.substr(pos) : markdown.substr(pos, nl - pos);
    if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
    lines.push_back(line);
    if (nl == std::string_view::npos) break;
    pos = nl + 1;
  }

  std::string out, para_buf;
  out.reserve(markdown.size());
  auto appendLine = [&](std::string_view text) {
    std::string cleaned = trimAscii(cleanInlineMarkdown(text));
    if (!cleaned.empty()) {
      if (!out.empty()) out.push_back('\n');
      out.append(cleaned);
    }
  };
  auto flushPara = [&]() {
    if (!para_buf.empty()) { appendLine(para_buf); para_buf.clear(); }
  };

  bool in_fence = false, in_block_math = false, in_html_comment = false;
  char fence_char = 0;
  size_t fence_len = 0;

  for (size_t idx = 0; idx < lines.size(); ++idx) {
    std::string_view raw = lines[idx];
    std::string trimmed = trimAscii(raw);

    // 围栏代码块 ``` / ~~~ 整块跳过
    if (in_fence) {
      size_t run = 0;
      while (run < trimmed.size() && trimmed[run] == fence_char) ++run;
      if (run >= fence_len && trimAscii(std::string_view(trimmed).substr(run)).empty()) in_fence = false;
      continue;
    }
    if (trimmed.size() >= 3 && (trimmed[0] == '`' || trimmed[0] == '~')) {
      size_t run = 0;
      while (run < trimmed.size() && trimmed[run] == trimmed[0]) ++run;
      // 反引号围栏信息串中不得包含反引号，避免行内 ```code``` 被误判为代码块起点
      if (run >= 3 && (trimmed[0] == '~' || trimmed.find('`', run) == std::string::npos)) {
        flushPara(); in_fence = true; fence_char = trimmed[0]; fence_len = run; continue;
      }
    }

    // 多行 HTML 注释与块级公式 $$...$$ 跳过
    if (in_html_comment) { if (trimmed.find("-->") != std::string::npos) in_html_comment = false; continue; }
    if (trimmed.starts_with("<!--") && trimmed.find("-->") == std::string::npos) { flushPara(); in_html_comment = true; continue; }
    if (in_block_math) { if (trimmed.find("$$") != std::string::npos) in_block_math = false; continue; }
    if (trimmed.starts_with("$$")) {
      flushPara();
      if (trimmed.size() < 4 || trimmed.find("$$", 2) == std::string::npos) in_block_math = true;
      continue;
    }

    if (trimmed.empty() || isThematicBreakLine(trimmed) || isFootnoteOrLinkDefLine(raw)) { flushPara(); continue; }

    // GFM 管道表格整块跳过
    if (trimmed.find('|') != std::string::npos && idx + 1 < lines.size() && isTableDelimiterLine(lines[idx + 1])) {
      flushPara(); ++idx;
      while (idx + 1 < lines.size() && lines[idx + 1].find('|') != std::string_view::npos && !trimAscii(lines[idx + 1]).empty()) ++idx;
      continue;
    }
    // 纯 HTML 块行跳过（保留含内联标签的正常正文行）
    if (isHtmlBlockLine(trimmed)) { flushPara(); continue; }

    // 剥离引用前缀 >
    std::string_view content = raw;
    while (!content.empty()) {
      size_t sp = 0;
      while (sp < content.size() && (content[sp] == ' ' || content[sp] == '\t')) ++sp;
      if (sp < content.size() && content[sp] == '>') {
        content.remove_prefix(sp + 1);
        if (!content.empty() && content.front() == ' ') content.remove_prefix(1);
      } else {
        content.remove_prefix(sp);
        break;
      }
    }
    if (content.empty()) { flushPara(); continue; }

    // 标题行 # Heading
    if (content.front() == '#') {
      size_t hashes = 0;
      while (hashes < content.size() && hashes < 6 && content[hashes] == '#') ++hashes;
      if (hashes > 0 && hashes < content.size() && (content[hashes] == ' ' || content[hashes] == '\t')) {
        flushPara();
        std::string_view heading = content.substr(hashes + 1);
        while (!heading.empty() && (heading.back() == '#' || heading.back() == ' ')) heading.remove_suffix(1);
        appendLine(heading);
        continue;
      }
    }

    // 无序/有序列表项与任务复选框
    bool is_list = false;
    std::string_view item = content;
    if (content.size() >= 2 && (content[0] == '-' || content[0] == '*' || content[0] == '+') &&
        (content[1] == ' ' || content[1] == '\t')) {
      is_list = true;
      item = content.substr(2);
    } else {
      size_t d = 0;
      while (d < content.size() && std::isdigit(static_cast<unsigned char>(content[d]))) ++d;
      if (d > 0 && d + 1 < content.size() && (content[d] == '.' || content[d] == ')') &&
          (content[d + 1] == ' ' || content[d + 1] == '\t')) {
        is_list = true;
        item = content.substr(d + 2);
      }
    }
    if (is_list) {
      flushPara();
      if (item.size() >= 4 && item[0] == '[' &&
          (item[1] == ' ' || item[1] == 'x' || item[1] == 'X') && item[2] == ']' && item[3] == ' ') {
        item.remove_prefix(4);
      }
      appendLine(item);
      continue;
    }

    if (!para_buf.empty()) para_buf.push_back(' ');
    para_buf.append(content);
  }
  flushPara();
  return trimAscii(out);
}

// 按约 30s 朗读时长与句界切分纯文本，每段严格 <= 5000 UTF-16 码元
std::vector<std::string> splitIntoSpeechSegments(std::string_view text) {
  const auto cps = decodeUtf8CodePoints(text);
  if (cps.empty()) return {};

  std::vector<std::pair<size_t, size_t>> clauses;
  size_t c_start = 0;
  for (size_t i = 0; i < cps.size(); ++i) {
    auto next_cp = (i + 1 < cps.size()) ? std::optional<uint32_t>(cps[i + 1].cp) : std::nullopt;
    if (pausesAtCp(cps[i].cp, next_cp)) {
      clauses.emplace_back(c_start, i + 1);
      c_start = i + 1;
    }
  }
  if (c_start < cps.size()) clauses.emplace_back(c_start, cps.size());

  std::vector<SpeechUnit> units;
  auto pushUnit = [&](size_t s_idx, size_t e_idx) {
    if (s_idx >= e_idx) return;
    SpeechUnit u;
    u.byte_start = cps[s_idx].byte_offset;
    u.byte_end = cps[e_idx - 1].byte_offset + cps[e_idx - 1].byte_len;
    for (size_t k = s_idx; k < e_idx; ++k) {
      u.utf16_len += cps[k].utf16_len;
      u.ms += weightMsCp(cps[k].cp, (k + 1 < e_idx) ? std::optional<uint32_t>(cps[k + 1].cp) : std::nullopt);
      if (isReadableCp(cps[k].cp)) u.readable = true;
    }
    const uint32_t last_cp = cps[e_idx - 1].cp;
    u.tail = isStrongMarkCp(last_cp) ? UnitTail::Strong : ((isWeakMarkCp(last_cp) || last_cp == ' ') ? UnitTail::Weak : UnitTail::Hard);
    units.push_back(u);
  };
  for (const auto& [cs, ce] : clauses) {
    for (size_t cur = cs; cur < ce;) {
      size_t u16 = 0, k = cur, last_space = std::string::npos;
      while (k < ce && u16 + cps[k].utf16_len <= kClauseUnitCap) {
        if (cps[k].cp == ' ') last_space = k;
        u16 += cps[k].utf16_len; ++k;
      }
      if (k == ce) { pushUnit(cur, ce); break; }
      const size_t cut = (last_space != std::string::npos && last_space > cur) ? (last_space + 1) : std::max(cur + 1, k);
      pushUnit(cur, cut); cur = cut;
    }
  }
  if (units.empty()) return {};

  int total_ms = 0;
  for (const auto& u : units) total_ms += u.ms;
  std::vector<bool> readable_after(units.size(), false);
  bool later = false;
  for (size_t i = units.size(); i-- > 0;) { readable_after[i] = later; later = later || units[i].readable; }

  std::vector<std::string> segments;
  size_t seg_start = 0, seg_end = 0, seg_utf16 = 0;
  int seg_ms = 0, spent_ms = 0;
  bool seg_readable = false;
  for (size_t i = 0; i < units.size(); ++i) {
    const auto& p = units[i];
    spent_ms += p.ms;
    if (!seg_readable && !p.readable) { seg_start = p.byte_end; continue; }
    if (!seg_readable) seg_start = p.byte_start;
    seg_readable = true; seg_ms += p.ms; seg_utf16 += p.utf16_len;
    if (p.readable) seg_end = p.byte_end;
    if (i + 1 >= units.size() || !readable_after[i]) continue;
    const bool full = (seg_utf16 + units[i + 1].utf16_len) > kMaxSegmentUtf16Units;
    const bool due = (seg_ms >= kTargetSegmentMs) && ((total_ms - spent_ms) > kTargetSegmentMs / 2) &&
                     (p.tail == UnitTail::Strong || (p.tail == UnitTail::Weak && seg_ms >= (kTargetSegmentMs * 3) / 2) ||
                      seg_ms >= kTargetSegmentMs * 2);
    if (!full && !due) continue;
    segments.emplace_back(text.substr(seg_start, p.byte_end - seg_start));
    seg_start = seg_end = p.byte_end; seg_utf16 = 0; seg_ms = 0; seg_readable = false;
  }
  if (seg_readable && seg_end > seg_start) segments.emplace_back(text.substr(seg_start, seg_end - seg_start));
  return segments;
}

bool isRecoverableTtsError(std::string_view code) noexcept {
  return code == "rate-limited" || code == "timeout" ||
         code == "service-unavailable" || code == "service-error" || code == "network-error";
}

}  // namespace read_aloud_detail

}  // namespace dsh::plugin
