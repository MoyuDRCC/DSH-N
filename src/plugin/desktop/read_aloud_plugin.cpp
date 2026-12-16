#include "plugin/desktop/audio/deepseek_audio_client.h"
#include "plugin/desktop/audio/pcm_audio_player.h"
#include "plugin/desktop/desktop_registrars.h"
#include "plugin/services/read_aloud_service.h"

#include "llm/types.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace dsh::plugin {

namespace {

constexpr int kTargetSegmentMs = 30'000;        // 单段目标朗读时长约 30s
constexpr size_t kMaxSegmentUtf16Units = 5000;  // 单段上限 5000 UTF-16 码元（对应服务端 10000 计费单位）
constexpr size_t kClauseUnitCap = 100;          // 无停顿长句切片上限
constexpr size_t kInlineMathLimit = 20;         // 行内公式 <= 20 字符按字面朗读，超出跳过
constexpr double kDispatchBelowSeconds = 15.0;  // 剩余未播音频 < 15s 时拉取下一段

constexpr std::string_view kSampleTextZh = "你好，这是语音朗读的试听。";
constexpr std::string_view kSampleTextEn = "Hello, this is how read aloud sounds.";

std::string normalizeVoice(std::string_view raw) { return (raw == "tide") ? "tide" : "stella"; }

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

struct CachedAudioAuth {
  bool ready = false;
  bool has_account = false;
  bool has_api_key = false;
  bool operator==(const CachedAudioAuth&) const = default;
};

constexpr auto kAuthCacheTtl = std::chrono::seconds(5);

// 云端语音朗读服务实现（按需低水位拉流 + 30s 分段 + 断点续播 + 音色试听）
class ReadAloudServiceImpl final : public ReadAloudService,
                                   public std::enable_shared_from_this<ReadAloudServiceImpl> {
public:
  ReadAloudServiceImpl(audio::DeepSeekAudioDeps deps, ThreadPool* pool, std::string voice)
      : deps_(std::move(deps)), pool_(pool), configured_voice_(normalizeVoice(voice)) {}

  ~ReadAloudServiceImpl() override { shutdownAndDrain(); }

  void shutdownAndDrain() {
    { std::scoped_lock tlk(task_mu_); stopping_service_ = true; }
    { std::scoped_lock nlk(notify_mu_); ui_notify_ = nullptr; }
    {
      std::scoped_lock plk(player_op_mu_);
      std::shared_ptr<std::stop_source> prev_stop;
      {
        std::scoped_lock lk(mu_);
        ++run_gen_;
        prev_stop = std::move(active_stop_);
        failed_resume_.reset();
        resetStateLocked(ReadAloudPhase::Idle);
      }
      if (prev_stop) prev_stop->request_stop();
      player_.stopImmediate();
    }
    std::unique_lock tlk(task_mu_);
    task_cv_.wait(tlk, [&]() { return active_tasks_ == 0; });
  }

  void updateVoice(std::string_view voice) {
    {
      std::scoped_lock lk(mu_);
      configured_voice_ = normalizeVoice(voice);
      if (phase_ == ReadAloudPhase::Idle) active_voice_ = configured_voice_;
    }
    invalidateAuthCache();
    notifyUi();
  }

  // 标记音频凭据缓存失效并在后台线程池触发异步刷新
  void invalidateAuthCache() {
    {
      std::scoped_lock alk(auth_mu_);
      auth_dirty_ = true;
    }
    refreshAuthAsync(false);
  }

  // 后台异步探测音频凭据并刷新内存缓存，避免在 UI 线程同步读盘
  void refreshAuthAsync(bool force = false) const {
    const auto now = std::chrono::steady_clock::now();
    {
      std::scoped_lock alk(auth_mu_);
      if (auth_refreshing_) return;
      const bool expired = !auth_initialized_ || (now - last_auth_probe_ >= kAuthCacheTtl);
      if (!force && !auth_dirty_ && !expired) return;
      auth_refreshing_ = true;
      auth_dirty_ = false;
    }
    if (!pool_) {
      const auto auth = audio::probeDeepSeekAudioAuth(deps_);
      const bool changed = commitAuthProbe(auth);
      {
        std::scoped_lock alk(auth_mu_);
        auth_refreshing_ = false;
      }
      if (changed && !isStoppingService()) notifyUi();
      return;
    }
    bool can_run = false;
    {
      std::scoped_lock tlk(task_mu_);
      if (!stopping_service_) {
        ++active_tasks_;
        can_run = true;
      }
    }
    if (!can_run) {
      std::scoped_lock alk(auth_mu_);
      auth_refreshing_ = false;
      return;
    }
    auto self = shared_from_this();
    std::shared_ptr<void> guard(nullptr, [self](void*) noexcept {
      {
        std::scoped_lock alk(self->auth_mu_);
        self->auth_refreshing_ = false;
      }
      {
        std::scoped_lock tlk(self->task_mu_);
        if (self->active_tasks_ > 0) --self->active_tasks_;
      }
      self->task_cv_.notify_all();
    });
    pool_->post([guard = std::move(guard), self]() {
      if (self->isStoppingService()) return;
      const auto auth = audio::probeDeepSeekAudioAuth(self->deps_);
      const bool changed = self->commitAuthProbe(auth);
      if (changed && !self->isStoppingService()) self->notifyUi();
    });
  }

  ReadAloudSnapshot snapshot() const override {
    ReadAloudSnapshot snap;
    {
      std::scoped_lock lk(mu_);
      snap.phase = phase_; snap.session_id = session_id_; snap.message_id = message_id_;
      snap.voice = active_voice_.empty() ? configured_voice_ : active_voice_;
      snap.sampling = sampling_; snap.current_segment = current_segment_; snap.total_segments = total_segments_;
      snap.error_code = error_code_; snap.error_message = error_message_;
    }
    CachedAudioAuth auth_snap;
    bool need_async_refresh = false;
    {
      std::scoped_lock alk(auth_mu_);
      auth_snap = cached_auth_;
      if (pool_ && !auth_refreshing_) {
        const auto now = std::chrono::steady_clock::now();
        need_async_refresh = auth_dirty_ || !auth_initialized_ || (now - last_auth_probe_ >= kAuthCacheTtl);
      }
    }
    if (need_async_refresh) refreshAuthAsync(false);
    snap.ready = auth_snap.ready;
    snap.has_account = auth_snap.has_account;
    snap.has_api_key = auth_snap.has_api_key;
    return snap;
  }

  void toggleReadMessage(std::string_view session_id,
                         std::string_view message_id,
                         std::string_view markdown_text) override {
    std::shared_ptr<std::stop_source> prev_stop, next_stop;
    uint64_t gen = 0, audio_gen = 0;
    std::vector<std::string> segments;
    int start_index = 0;
    std::string voice;
    bool skip_dispatch = false;

    if (isStoppingService()) return;
    {
      // 串行化状态切换与底层播放器 stopImmediate / beginSession，杜绝并发切段交叉重置音频队列
      std::scoped_lock plk(player_op_mu_);
      if (isStoppingService()) return;
      {
        std::scoped_lock lk(mu_);
        const bool same_active =
            !sampling_ && (phase_ == ReadAloudPhase::Loading || phase_ == ReadAloudPhase::Playing) &&
            session_id_ == session_id && message_id_ == message_id;
        prev_stop = std::move(active_stop_);
        ++run_gen_;
        if (same_active) {
          resetStateLocked(ReadAloudPhase::Idle);
          skip_dispatch = true;
        } else {
          voice = configured_voice_;
          // 命中可恢复错误断点且音色未变时，直接从失败段落续播
          if (failed_resume_ && failed_resume_->session_id == session_id &&
              failed_resume_->message_id == message_id && failed_resume_->voice == voice &&
              failed_resume_->failed_segment >= 0 &&
              static_cast<size_t>(failed_resume_->failed_segment) < failed_resume_->segments.size()) {
            segments = std::move(failed_resume_->segments);
            start_index = failed_resume_->failed_segment;
            failed_resume_.reset();
          } else {
            failed_resume_.reset();
            segments = splitIntoSpeechSegments(extractSpeechText(markdown_text));
          }
          if (segments.empty()) {
            resetStateLocked(ReadAloudPhase::Error);
            session_id_ = std::string(session_id); message_id_ = std::string(message_id);
            active_voice_ = voice; error_code_ = "no-text"; error_message_ = "该消息没有可朗读的文本内容";
            skip_dispatch = true;
          } else {
            gen = run_gen_;
            next_stop = std::make_shared<std::stop_source>(); active_stop_ = next_stop;
            phase_ = ReadAloudPhase::Loading; sampling_ = false;
            session_id_ = std::string(session_id); message_id_ = std::string(message_id);
            active_voice_ = voice; current_segment_ = start_index + 1;
            total_segments_ = static_cast<int>(segments.size());
            error_code_.clear(); error_message_.clear();
          }
        }
      }
      if (prev_stop) prev_stop->request_stop();
      player_.stopImmediate();
      if (!skip_dispatch) {
        audio_gen = player_.beginSession();
        if (!isCurrentRun(gen, next_stop->get_token())) {
          player_.stopImmediate(audio_gen);
          return;
        }
      }
    }
    notifyUi();
    if (skip_dispatch) return;

    dispatchWorker([self = shared_from_this(), gen, audio_gen, stop_src = std::move(next_stop),
                    sid = std::string(session_id), mid = std::string(message_id),
                    voice = std::move(voice), segments = std::move(segments), start_index]() mutable {
      self->runReadLoop(gen, audio_gen, stop_src->get_token(), std::move(sid), std::move(mid),
                        std::move(voice), std::move(segments), start_index);
    });
  }

  void toggleVoiceSample(std::string_view voice, bool english_ui) override {
    if (isStoppingService()) return;
    const std::string target_voice = voice.empty() ? configuredVoiceSnapshot() : normalizeVoice(voice);
    std::shared_ptr<std::stop_source> prev_stop, next_stop;
    uint64_t gen = 0, audio_gen = 0;
    bool stop_only = false;

    {
      std::scoped_lock plk(player_op_mu_);
      if (isStoppingService()) return;
      {
        std::scoped_lock lk(mu_);
        const bool same_sample =
            sampling_ && (phase_ == ReadAloudPhase::Loading || phase_ == ReadAloudPhase::Playing) &&
            active_voice_ == target_voice;
        prev_stop = std::move(active_stop_);
        ++run_gen_;
        if (same_sample) {
          resetStateLocked(ReadAloudPhase::Idle);
          stop_only = true;
        } else {
          gen = run_gen_;
          next_stop = std::make_shared<std::stop_source>(); active_stop_ = next_stop;
          phase_ = ReadAloudPhase::Loading; sampling_ = true;
          session_id_.clear(); message_id_.clear();
          active_voice_ = target_voice; current_segment_ = 1; total_segments_ = 1;
          error_code_.clear(); error_message_.clear();
        }
      }
      if (prev_stop) prev_stop->request_stop();
      player_.stopImmediate();
      if (!stop_only) {
        audio_gen = player_.beginSession();
        if (!isCurrentRun(gen, next_stop->get_token())) {
          player_.stopImmediate(audio_gen);
          return;
        }
      }
    }
    notifyUi();
    if (stop_only) return;

    std::string sample_text(english_ui ? kSampleTextEn : kSampleTextZh);
    dispatchWorker([self = shared_from_this(), gen, audio_gen, stop_src = std::move(next_stop),
                    target_voice, sample_text = std::move(sample_text)]() mutable {
      self->runSampleLoop(gen, audio_gen, stop_src->get_token(), target_voice, sample_text);
    });
  }

  void stop() override {
    bool changed = false;
    {
      std::scoped_lock plk(player_op_mu_);
      std::shared_ptr<std::stop_source> prev_stop;
      {
        std::scoped_lock lk(mu_);
        if (active_stop_ || phase_ != ReadAloudPhase::Idle || sampling_) {
          prev_stop = std::move(active_stop_);
          ++run_gen_;
          resetStateLocked(ReadAloudPhase::Idle);
          changed = true;
        }
      }
      if (prev_stop) prev_stop->request_stop();
      if (changed) player_.stopImmediate();
    }
    if (changed) notifyUi();
  }

  void onSessionChanged(std::string_view active_session_id) override {
    bool need_stop = false;
    {
      std::scoped_lock plk(player_op_mu_);
      std::shared_ptr<std::stop_source> prev_stop;
      {
        std::scoped_lock lk(mu_);
        if (failed_resume_ && failed_resume_->session_id != active_session_id) failed_resume_.reset();
        if (sampling_ || (!session_id_.empty() && session_id_ != active_session_id && phase_ != ReadAloudPhase::Idle)) {
          prev_stop = std::move(active_stop_);
          ++run_gen_;
          resetStateLocked(ReadAloudPhase::Idle);
          need_stop = true;
        }
      }
      if (prev_stop) prev_stop->request_stop();
      if (need_stop) player_.stopImmediate();
    }
    if (need_stop) notifyUi();
  }

  void setUiNotify(std::function<void()> cb) override { std::scoped_lock nlk(notify_mu_); ui_notify_ = std::move(cb); }

private:
  struct ResumePoint { std::string session_id, message_id, voice; std::vector<std::string> segments; int failed_segment = 0; };
  bool commitAuthProbe(const audio::DeepSeekAudioAuth& auth) const {
    const CachedAudioAuth next{auth.ready(), auth.has_account, auth.has_api_key};
    std::scoped_lock alk(auth_mu_);
    const bool changed = (cached_auth_ != next);
    cached_auth_ = next;
    auth_initialized_ = true;
    last_auth_probe_ = std::chrono::steady_clock::now();
    return changed;
  }
  std::string configuredVoiceSnapshot() const { std::scoped_lock lk(mu_); return configured_voice_; }
  void resetStateLocked(ReadAloudPhase next_phase) {
    phase_ = next_phase; sampling_ = false; session_id_.clear(); message_id_.clear();
    active_voice_ = configured_voice_; current_segment_ = 0; total_segments_ = 0;
    error_code_.clear(); error_message_.clear();
  }
  void notifyUi() const {
    std::function<void()> cb;
    { std::scoped_lock nlk(notify_mu_); cb = ui_notify_; }
    if (cb) cb();
  }
  bool isStoppingService() const { std::scoped_lock tlk(task_mu_); return stopping_service_; }
  bool isCurrentRun(uint64_t gen, std::stop_token stop) const {
    if (stop.stop_requested() || isStoppingService()) return false;
    std::scoped_lock lk(mu_);
    return run_gen_ == gen;
  }

  void dispatchWorker(std::function<void()> fn) {
    {
      std::scoped_lock tlk(task_mu_);
      if (stopping_service_) return;
      ++active_tasks_;
    }
    auto self = shared_from_this();
    // 在投递前创建 RAII 递减守卫并由闭包捕获，确保线程池停机丢弃任务时仍可唤醒排空等待
    std::shared_ptr<void> guard(nullptr, [self](void*) noexcept {
      { std::scoped_lock tlk(self->task_mu_); if (self->active_tasks_ > 0) --self->active_tasks_; }
      self->task_cv_.notify_all();
    });
    auto wrapped = [guard = std::move(guard), fn = std::move(fn)]() mutable {
      if (fn) fn();
    };
    if (pool_) pool_->post(std::move(wrapped));
    else std::thread(std::move(wrapped)).detach();
  }

  Result<void> synthesizeAndEnqueue(uint64_t gen, uint64_t audio_gen, std::stop_token stop,
                                    std::string_view text, std::string_view voice) {
    const auto auth = audio::probeDeepSeekAudioAuth(deps_);
    (void)commitAuthProbe(auth);
    std::optional<Error> player_err;
    auto res = audio::synthesizeViaDeepSeekTts(
        deps_, auth, text, voice,
        [&](std::span<const uint8_t> pcm_chunk) -> bool {
          if (!isCurrentRun(gen, stop)) return false;
          if (auto enq = player_.enqueuePcm(audio_gen, pcm_chunk); !enq) {
            player_err = std::move(enq.error());
            return false;
          }
          bool became_playing = false;
          {
            std::scoped_lock lk(mu_);
            if (run_gen_ != gen) return false;
            if (phase_ != ReadAloudPhase::Playing) {
              phase_ = ReadAloudPhase::Playing;
              became_playing = true;
            }
          }
          if (became_playing) notifyUi();
          return true;
        },
        stop);
    if (player_err) return std::move(*player_err);
    return res;
  }

  // 按需低水位分段朗读主循环：仅当待播音频 <= 15s 时请求下一段，早停绝不继续请求
  void runReadLoop(uint64_t gen, uint64_t audio_gen, std::stop_token stop,
                   std::string session_id, std::string message_id,
                   std::string voice, std::vector<std::string> segments, int start_index) {
    std::optional<Error> failed_err;
    int failed_idx = -1;

    for (size_t idx = static_cast<size_t>(start_index); idx < segments.size(); ++idx) {
      if (idx > static_cast<size_t>(start_index)) player_.waitForQueuedBelow(kDispatchBelowSeconds, stop, audio_gen);
      if (!isCurrentRun(gen, stop)) return;
      {
        std::scoped_lock lk(mu_);
        if (run_gen_ != gen) return;
        current_segment_ = static_cast<int>(idx) + 1;
        if (player_.queuedSeconds() <= 0.05) phase_ = ReadAloudPhase::Loading;
      }
      notifyUi();
      auto res = synthesizeAndEnqueue(gen, audio_gen, stop, segments[idx], voice);
      if (!isCurrentRun(gen, stop)) return;
      if (!res) { failed_err = std::move(res.error()); failed_idx = static_cast<int>(idx); break; }
    }
    // 等待已入队的音频播完再结束或上报错误
    player_.markEndOfStream(audio_gen);
    player_.waitForDrain(stop, audio_gen);
    if (!isCurrentRun(gen, stop)) return;
    {
      std::scoped_lock lk(mu_);
      if (run_gen_ != gen) return;
      active_stop_.reset();
      if (failed_err) {
        if (failed_idx >= 0 && isRecoverableTtsError(failed_err->code)) {
          failed_resume_ = ResumePoint{session_id, message_id, voice, std::move(segments), failed_idx};
        }
        phase_ = ReadAloudPhase::Error; error_code_ = failed_err->code; error_message_ = failed_err->message;
      } else {
        resetStateLocked(ReadAloudPhase::Idle);
      }
    }
    notifyUi();
  }

  void runSampleLoop(uint64_t gen, uint64_t audio_gen, std::stop_token stop,
                     const std::string& voice, const std::string& sample_text) {
    auto res = synthesizeAndEnqueue(gen, audio_gen, stop, sample_text, voice);
    if (!isCurrentRun(gen, stop)) return;
    player_.markEndOfStream(audio_gen);
    player_.waitForDrain(stop, audio_gen);
    if (!isCurrentRun(gen, stop)) return;
    {
      std::scoped_lock lk(mu_);
      if (run_gen_ != gen) return;
      active_stop_.reset();
      if (!res) {
        phase_ = ReadAloudPhase::Error; sampling_ = true;
        error_code_ = res.error().code; error_message_ = res.error().message;
      } else {
        resetStateLocked(ReadAloudPhase::Idle);
      }
    }
    notifyUi();
  }

  audio::DeepSeekAudioDeps deps_;
  ThreadPool* pool_ = nullptr;
  audio::PcmAudioPlayer player_;
  mutable std::mutex task_mu_;
  mutable std::condition_variable task_cv_;
  bool stopping_service_ = false;
  mutable size_t active_tasks_ = 0;
  mutable std::mutex auth_mu_;
  mutable CachedAudioAuth cached_auth_;
  mutable bool auth_initialized_ = false;
  mutable bool auth_dirty_ = true;
  mutable bool auth_refreshing_ = false;
  mutable std::chrono::steady_clock::time_point last_auth_probe_{};
  mutable std::mutex player_op_mu_, mu_, notify_mu_;
  uint64_t run_gen_ = 0;
  std::shared_ptr<std::stop_source> active_stop_;
  std::string configured_voice_ = "stella", active_voice_ = "stella";
  ReadAloudPhase phase_ = ReadAloudPhase::Idle;
  bool sampling_ = false;
  std::string session_id_, message_id_, error_code_, error_message_;
  int current_segment_ = 0, total_segments_ = 0;
  std::optional<ResumePoint> failed_resume_;
  std::function<void()> ui_notify_;
};

class ReadAloudPlugin final : public IPlugin {
public:
  bool onConfigChanged(const nlohmann::json& new_config) override {
    if (svc_) svc_->updateVoice(llm::jsonStrOr(new_config, "voice", "stella"));
    return true;
  }

  Result<void> activate(PluginContext& ctx) override {
    audio::DeepSeekAudioDeps deps{ctx.httpPtr(), ctx.credentialStorePtr(), ctx.providersPtr()};
    svc_ = std::make_shared<ReadAloudServiceImpl>(
        std::move(deps), ctx.threadPool(), llm::jsonStrOr(ctx.config(), "voice", "stella"));
    svc_->refreshAuthAsync(true);
    auto svc_ref = svc_;
    ctx.defer([svc_ref]() { svc_ref->shutdownAndDrain(); });
    ctx.provideService<ReadAloudService>(svc_);
    return Result<void>::success();
  }

private:
  std::shared_ptr<ReadAloudServiceImpl> svc_;
};

constexpr const char* kReadAloudDetailZh = R"MD(## 功能说明

在助手回复下方操作栏提供原生语音朗读按钮，使用 **DeepSeek 云端语音合成（24kHz PCM 流式）** 将回复逐段朗读，按字符计费：

- **开箱即用凭据**：已登录 DeepSeek 账号或配置 `DEEPSEEK_API_KEY` 即可直接使用，优先使用账号登录态。
- **智能清洗与按需分段**：自动过滤代码块、表格、块级公式、图片与 HTML，按约 30 秒语速分句分段，仅在待播缓冲低于 15 秒时拉取下一段，中途停止绝不继续请求后续段落。
- **断点续播与音色试听**：遇到临时限流或超时后再次点击可从中断段续播；支持在设置中切换并试听 **海星（女声）** 与 **暗潮（男声）**。
)MD";

constexpr const char* kReadAloudDetailEn = R"MD(## Overview

Adds a native Read Aloud action to assistant replies, streaming 24 kHz mono PCM from **DeepSeek Cloud Speech Synthesis** (billed per character):

- **Account & API key ready**: Works automatically with a DeepSeek account sign-in (preferred) or `DEEPSEEK_API_KEY`.
- **Markdown cleanup & paced streaming**: Strips fenced code blocks, tables, block math, images, and HTML; segments prose into ~30-second chunks and fetches the next segment only when less than 15 seconds of buffered audio remain.
- **Resume & voice audition**: Automatically resumes from the failed segment after transient rate-limit or timeout errors, and supports auditioning **Stella (Female)** and **Tide (Male)** voices.
)MD";

}  // namespace

void registerReadAloudPlugin(PluginManager& mgr) {
  PluginManifest m;
  m.id = "read-aloud";
  m.package_name = "@deepseek-ai/dsh-read-aloud-bundle";
  m.name_zh = "语音朗读"; m.name_en = "Read aloud";
  m.desc_zh = "登录 DeepSeek 账号或配置 API Key 后，朗读助手回复。使用 DeepSeek 云端语音合成，按字符计费。";
  m.desc_en = "Read assistant replies aloud with DeepSeek cloud speech synthesis through a DeepSeek account or API key. Synthesis is billed per character.";
  m.detail_zh = kReadAloudDetailZh; m.detail_en = kReadAloudDetailEn;
  m.icon = "volume"; m.experimental = true; m.listed_by_default = true; m.default_enabled = false;

  ConfigFieldSpec voice_spec;
  voice_spec.key = "voice"; voice_spec.kind = ConfigFieldKind::Select; voice_spec.default_value = "stella";
  voice_spec.title_zh = "朗读音色"; voice_spec.title_en = "Voice";
  voice_spec.desc_zh = "选择 DeepSeek 云端语音合成音色";
  voice_spec.desc_en = "Choose the voice used for DeepSeek cloud speech synthesis";
  voice_spec.options = {{"stella", "海星（女声）"}, {"tide", "暗潮（男声）"}};
  voice_spec.options_en = {{"stella", "Stella (Female)"}, {"tide", "Tide (Male)"}};
  m.config_schema = {std::move(voice_spec)};
  m.declared_components = {
      {"service", "text-to-speech-deepseek", "DeepSeek cloud speech synthesis (24kHz PCM streaming)", true, false, "DeepSeek 云端语音合成服务（24kHz PCM 流式）"},
      {"service", "ui-read-aloud", "Assistant reply read-aloud control & voice audition", true, false, "助手回复朗读控制与音色试听"},
  };
  mgr.registerBuiltin(std::move(m), []() { return std::make_unique<ReadAloudPlugin>(); });
}

}  // namespace dsh::plugin
