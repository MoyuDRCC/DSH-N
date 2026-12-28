#include "ui/model/quote_markdown_internal.h"

#include <algorithm>
#include <cwctype>
#include <utility>

namespace dsh::ui {
namespace quote_detail {
namespace {

// 行内 Markdown 解析（样式/链接/公式）与块级解析；共享类型与公开入口分别见 internal 头与 quote_markdown.cpp。
bool isBlankLine(const std::wstring& line) {
  for (wchar_t c : line) {
    if (c != L' ' && c != L'\t') return false;
  }
  return true;
}

size_t leadingColumns(const std::wstring& line) {
  size_t cols = 0;
  for (wchar_t c : line) {
    if (c == L' ') ++cols;
    else if (c == L'\t') cols += 4;
    else break;
  }
  return cols;
}

std::wstring removeLeadingColumns(const std::wstring& line, size_t cols) {
  size_t used = 0;
  size_t i = 0;
  while (i < line.size() && used < cols) {
    if (line[i] == L' ') { ++used; ++i; }
    else if (line[i] == L'\t') { used += 4; ++i; }
    else break;
  }
  return line.substr(i);
}

bool startsWithW(std::wstring_view s, std::wstring_view p) {
  return s.size() >= p.size() && s.compare(0, p.size(), p) == 0;
}

bool endsWithW(std::wstring_view s, std::wstring_view p) {
  return s.size() >= p.size() && s.compare(s.size() - p.size(), p.size(), p) == 0;
}

bool isAsciiAlnum(wchar_t c) {
  return (c >= L'a' && c <= L'z') || (c >= L'A' && c <= L'Z') || (c >= L'0' && c <= L'9');
}

void appendTextNode(std::vector<InlineNode>& out, std::wstring_view text, uint16_t style) {
  if (text.empty()) return;
  if (!out.empty() && out.back().kind == InlineKind::Text && out.back().style == style) {
    out.back().text.append(text);
    return;
  }
  InlineNode n;
  n.kind = InlineKind::Text;
  n.text.assign(text);
  n.style = style;
  out.push_back(std::move(n));
}

std::wstring unescapePlain(std::wstring_view s) {
  std::wstring out;
  out.reserve(s.size());
  for (size_t i = 0; i < s.size(); ++i) {
    if (s[i] == L'\\' && i + 1 < s.size()) { ++i; out.push_back(s[i]); }
    else out.push_back(s[i]);
  }
  return out;
}

bool isAsciiPunct(wchar_t c) {
  switch (c) {
    case L'!': case L'"': case L'#': case L'$': case L'%': case L'&': case L'\'': case L'(': case L')':
    case L'*': case L'+': case L',': case L'-': case L'.': case L'/': case L':': case L';': case L'<':
    case L'=': case L'>': case L'?': case L'@': case L'[': case L'\\': case L']': case L'^': case L'_':
    case L'`': case L'{': case L'|': case L'}': case L'~':
      return true;
    default:
      return false;
  }
}

size_t findClosingMarker(const std::wstring& s, size_t from, size_t end, wchar_t marker, size_t markerLen) {
  for (size_t j = from; j + markerLen <= end; ++j) {
    if (s[j] == L'\\') { ++j; continue; }
    if (s[j] == marker) {
      bool ok = true;
      for (size_t k = 1; k < markerLen; ++k) {
        if (s[j + k] != marker) { ok = false; break; }
      }
      if (ok) return j;
    }
  }
  return std::wstring::npos;
}

// 解析行内 Markdown（段落/标题/列表项/表格单元格共用）；支持粗斜体、删除线、行内 code、TeX、链接与图片。
void parseInline(const std::wstring& s, size_t begin, size_t end, uint16_t style, const LinkDefs& link_defs,
                 std::vector<InlineNode>& out);

bool parseLinkOrImage(const std::wstring& s, size_t i, size_t end, uint16_t style, const LinkDefs& link_defs,
                      std::vector<InlineNode>& out, size_t& next) {
  const bool image = (i + 1 < end && s[i] == L'!' && s[i + 1] == L'[');
  size_t labelStart = image ? i + 2 : i + 1;
  if (!image && s[i] != L'[') return false;
  size_t close = std::wstring::npos;
  int depth = 1;
  for (size_t j = labelStart; j < end; ++j) {
    if (s[j] == L'\\') { ++j; continue; }
    if (s[j] == L'[') ++depth;
    else if (s[j] == L']') {
      if (--depth == 0) { close = j; break; }
    }
  }
  if (close == std::wstring::npos || close + 1 >= end || s[close + 1] != L'(') return false;
  size_t urlStart = close + 2;
  size_t urlEnd = std::wstring::npos;
  int paren = 1;
  for (size_t j = urlStart; j < end; ++j) {
    if (s[j] == L'\\') { ++j; continue; }
    if (s[j] == L'(') ++paren;
    else if (s[j] == L')') {
      if (--paren == 0) { urlEnd = j; break; }
    }
  }
  if (urlEnd == std::wstring::npos) return false;
  std::wstring url = trimWs(std::wstring_view(s).substr(urlStart, urlEnd - urlStart));
  // 链接目标可能带 title：仅取空白前的 URL；其余忽略
  if (const size_t sp = url.find_first_of(L" \t"); sp != std::wstring::npos) url = url.substr(0, sp);
  std::wstring labelSrc = s.substr(labelStart, close - labelStart);
  if (image) {
    InlineNode n;
    n.kind = InlineKind::Image;
    n.text = unescapePlain(labelSrc);
    n.url = std::move(url);
    n.style = style;
    out.push_back(std::move(n));
  } else {
    InlineNode n;
    n.kind = InlineKind::Link;
    n.url = std::move(url);
    parseInline(labelSrc, 0, labelSrc.size(), style, link_defs, n.children);
    if (n.children.empty()) n.text = unescapePlain(labelSrc);
    out.push_back(std::move(n));
  }
  next = urlEnd + 1;
  return true;
}

std::wstring normalizeLinkLabel(std::wstring_view label) {
  const std::wstring trimmed = trimWs(label);
  std::wstring out;
  bool pendingSpace = false;
  for (wchar_t c : trimmed) {
    if (isSpaceW(c)) {
      if (!out.empty()) pendingSpace = true;
      continue;
    }
    if (pendingSpace) { out.push_back(L' '); pendingSpace = false; }
    out.push_back(static_cast<wchar_t>(std::towlower(c)));
  }
  return out;
}

// 引用式链接/图片：[text][label]、[text][] 与快捷 [label]，按定义表解析为与内联链接等价的节点。
bool parseReferenceLink(const std::wstring& s, size_t i, size_t end, uint16_t style, const LinkDefs& link_defs,
                        std::vector<InlineNode>& out, size_t& next) {
  const bool image = (i + 1 < end && s[i] == L'!' && s[i + 1] == L'[');
  if (!image && s[i] != L'[') return false;
  const size_t labelStart = image ? i + 2 : i + 1;
  size_t close = std::wstring::npos;
  int depth = 1;
  for (size_t j = labelStart; j < end; ++j) {
    if (s[j] == L'\\') { ++j; continue; }
    if (s[j] == L'[') ++depth;
    else if (s[j] == L']' && --depth == 0) { close = j; break; }
  }
  if (close == std::wstring::npos) return false;
  size_t refStart = labelStart, refEnd = close, afterClose = close + 1;
  if (afterClose < end && s[afterClose] == L'[') {
    size_t refClose = std::wstring::npos;
    for (size_t j = afterClose + 1; j < end; ++j) {
      if (s[j] == L'\\') { ++j; continue; }
      if (s[j] == L']') { refClose = j; break; }
    }
    if (refClose == std::wstring::npos) return false;
    if (refClose > afterClose + 1) { refStart = afterClose + 1; refEnd = refClose; }
    afterClose = refClose + 1;
  }
  const auto it = link_defs.find(normalizeLinkLabel(std::wstring_view(s).substr(refStart, refEnd - refStart)));
  if (it == link_defs.end()) return false;
  if (image) {
    InlineNode n;
    n.kind = InlineKind::Image;
    n.text = unescapePlain(s.substr(labelStart, close - labelStart));
    n.url = it->second;
    n.style = style;
    out.push_back(std::move(n));
  } else {
    InlineNode n;
    n.kind = InlineKind::Link;
    n.url = it->second;
    parseInline(s, labelStart, close, style, link_defs, n.children);
    if (n.children.empty()) n.text = unescapePlain(s.substr(labelStart, close - labelStart));
    out.push_back(std::move(n));
  }
  next = afterClose;
  return true;
}

void trimTrailingTextSpaces(std::vector<InlineNode>& out) {
  while (!out.empty() && out.back().kind == InlineKind::Text) {
    std::wstring& t = out.back().text;
    while (!t.empty() && t.back() == L' ') t.pop_back();
    if (!t.empty()) break;
    out.pop_back();
  }
}

void parseInline(const std::wstring& s, size_t begin, size_t end, uint16_t style, const LinkDefs& link_defs,
                 std::vector<InlineNode>& out) {
  size_t i = begin;
  while (i < end) {
    const wchar_t ch = s[i];
    if (ch == L'\\' && i + 1 < end) {
      const wchar_t nx = s[i + 1];
      if (nx == L'\n') {
        trimTrailingTextSpaces(out);
        InlineNode n; n.kind = InlineKind::HardBreak; out.push_back(std::move(n)); i += 2; continue;
      }
      if (nx == L'(') {
        size_t close = s.find(L"\\)", i + 2);
        if (close != std::wstring::npos && close < end) {
          InlineNode n; n.kind = InlineKind::Math; n.text = trimWs(std::wstring_view(s).substr(i + 2, close - (i + 2))); n.style = style;
          if (!n.text.empty()) { out.push_back(std::move(n)); i = close + 2; continue; }
        }
      }
      if (nx == L'[') {
        size_t close = s.find(L"\\]", i + 2);
        if (close != std::wstring::npos && close < end) {
          InlineNode n; n.kind = InlineKind::Math; n.display_math = true; n.text = trimWs(std::wstring_view(s).substr(i + 2, close - (i + 2))); n.style = style;
          if (!n.text.empty()) { out.push_back(std::move(n)); i = close + 2; continue; }
        }
      }
      if (isAsciiPunct(nx)) {
        appendTextNode(out, std::wstring_view(&s[i + 1], 1), style);
        i += 2;
        continue;
      }
    }
    if (ch == L'\n') {
      trimTrailingTextSpaces(out);
      InlineNode n; n.kind = InlineKind::HardBreak; out.push_back(std::move(n)); ++i; continue;
    }
    if (ch == L'`') {
      size_t run = 1;
      while (i + run < end && s[i + run] == L'`') ++run;
      size_t j = i + run;
      size_t close = std::wstring::npos;
      while (j < end) {
        if (s[j] == L'`') {
          size_t r2 = 1; while (j + r2 < end && s[j + r2] == L'`') ++r2;
          if (r2 == run) { close = j; break; }
          j += r2;
        } else { ++j; }
      }
      if (close != std::wstring::npos) {
        std::wstring content = s.substr(i + run, close - (i + run));
        for (wchar_t& c : content) if (c == L'\n') c = L' ';
        if (content.size() >= 2 && content.front() == L' ' && content.back() == L' ' && content.find_first_not_of(L' ') != std::wstring::npos) {
          content = content.substr(1, content.size() - 2);
        }
        InlineNode n; n.kind = InlineKind::Code; n.text = std::move(content); n.style = style;
        out.push_back(std::move(n));
        i = close + run;
        continue;
      }
    }
    if (ch == L'$') {
      if (i + 1 < end && s[i + 1] == L'$') {
        size_t close = s.find(L"$$", i + 2);
        if (close != std::wstring::npos && close < end) {
          std::wstring tex = trimWs(std::wstring_view(s).substr(i + 2, close - (i + 2)));
          if (!tex.empty()) { InlineNode n; n.kind = InlineKind::Math; n.display_math = true; n.text = std::move(tex); n.style = style; out.push_back(std::move(n)); i = close + 2; continue; }
        }
      } else {
        size_t j = i + 1;
        size_t close = std::wstring::npos;
        while (j < end) {
          if (s[j] == L'\\') { j += 2; continue; }
          if (s[j] == L'$') { if (j + 1 < end && s[j + 1] == L'$') { j += 2; continue; } close = j; break; }
          ++j;
        }
        if (close != std::wstring::npos) {
          std::wstring tex = trimWs(std::wstring_view(s).substr(i + 1, close - (i + 1)));
          if (!tex.empty()) { InlineNode n; n.kind = InlineKind::Math; n.text = std::move(tex); n.style = style; out.push_back(std::move(n)); i = close + 1; continue; }
        }
      }
    }
    if (ch == L'!' && i + 1 < end && s[i + 1] == L'[') {
      size_t next = i;
      if (parseLinkOrImage(s, i, end, style, link_defs, out, next)) { i = next; continue; }
      if (parseReferenceLink(s, i, end, style, link_defs, out, next)) { i = next; continue; }
    }
    if (ch == L'[') {
      size_t next = i;
      if (parseLinkOrImage(s, i, end, style, link_defs, out, next)) { i = next; continue; }
      if (parseReferenceLink(s, i, end, style, link_defs, out, next)) { i = next; continue; }
    }
    if (ch == L'*' || ch == L'_' || ch == L'~') {
      const wchar_t marker = ch;
      size_t markerLen = 1;
      uint16_t addStyle = (marker == L'~') ? kStrike : kEm;
      if (ch == L'*' || ch == L'_') {
        if (i + 1 < end && s[i + 1] == marker) { markerLen = 2; addStyle = kStrong; }
      } else if (i + 1 < end && s[i + 1] == L'~') {
        markerLen = 2;
      }
      bool can = true;
      if (marker == L'_' && markerLen == 1) {
        const bool prevAlnum = i > begin && isAsciiAlnum(s[i - 1]);
        const bool nextAlnum = i + 1 < end && isAsciiAlnum(s[i + 1]);
        if (prevAlnum || nextAlnum) can = false;
      }
      if (can) {
        size_t close = findClosingMarker(s, i + markerLen, end, marker, markerLen);
        if (close != std::wstring::npos && close > i + markerLen) {
          parseInline(s, i + markerLen, close, style | addStyle, link_defs, out);
          i = close + markerLen;
          continue;
        }
      }
    }
    // 无特殊语法：合并连续普通文本（遇到下个特殊字符或转义停止）
    size_t j = i;
    while (j < end) {
      const wchar_t c = s[j];
      if (c == L'\\' || c == L'\n' || c == L'`' || c == L'$' || c == L'[' || c == L'*' || c == L'_' || c == L'~') break;
      if (c == L'!' && j + 1 < end && s[j + 1] == L'[') break;
      ++j;
    }
    if (j == i) {
      appendTextNode(out, std::wstring_view(&s[i], 1), style);
      ++i;
    } else {
      appendTextNode(out, std::wstring_view(s).substr(i, j - i), style);
      i = j;
    }
  }
}

bool isThematicBreakLine(const std::wstring& line) {
  size_t i = 0;
  size_t cols = 0;
  while (i < line.size() && cols < 4 && (line[i] == L' ' || line[i] == L'\t')) { cols += (line[i] == L'\t') ? 4 : 1; ++i; }
  if (cols > 3) return false;
  wchar_t marker = 0;
  int count = 0;
  for (; i < line.size(); ++i) {
    const wchar_t c = line[i];
    if (c == L' ' || c == L'\t') continue;
    if (c != L'-' && c != L'*' && c != L'_') return false;
    if (marker == 0) marker = c;
    else if (marker != c) return false;
    ++count;
  }
  return count >= 3;
}

bool parseHeadingLine(const std::wstring& line, int& level, std::wstring& content) {
  size_t i = 0;
  size_t cols = 0;
  while (i < line.size() && cols < 4 && (line[i] == L' ' || line[i] == L'\t')) { cols += (line[i] == L'\t') ? 4 : 1; ++i; }
  if (cols > 3 || i >= line.size() || line[i] != L'#') return false;
  int n = 0;
  while (i + n < line.size() && line[i + n] == L'#') ++n;
  if (n < 1 || n > 6) return false;
  if (i + n < line.size() && line[i + n] != L' ' && line[i + n] != L'\t') return false;
  level = n;
  content = trimWs(std::wstring_view(line).substr(i + n));
  // 去除 ATX 标题可选的闭合 # 串（前有空白才视作闭合）
  size_t e = content.size();
  while (e > 0 && content[e - 1] == L'#') --e;
  if (e < content.size() && e > 0 && (content[e - 1] == L' ' || content[e - 1] == L'\t')) content = trimWs(std::wstring_view(content).substr(0, e));
  return true;
}

bool parseFenceStart(const std::wstring& line, wchar_t& fenceChar, size_t& fenceLen, std::wstring& info) {
  size_t i = 0;
  size_t cols = 0;
  while (i < line.size() && cols < 4 && (line[i] == L' ' || line[i] == L'\t')) { cols += (line[i] == L'\t') ? 4 : 1; ++i; }
  if (cols > 3 || i >= line.size()) return false;
  const wchar_t c = line[i];
  if (c != L'`' && c != L'~') return false;
  size_t n = 0;
  while (i + n < line.size() && line[i + n] == c) ++n;
  if (n < 3) return false;
  fenceChar = c;
  fenceLen = n;
  info = trimWs(std::wstring_view(line).substr(i + n));
  if (c == L'`' && info.find(L'`') != std::wstring::npos) return false;
  return true;
}

bool isFenceClose(const std::wstring& line, wchar_t fenceChar, size_t minLen) {
  size_t i = 0;
  size_t cols = 0;
  while (i < line.size() && cols < 4 && (line[i] == L' ' || line[i] == L'\t')) { cols += (line[i] == L'\t') ? 4 : 1; ++i; }
  if (cols > 3 || i >= line.size() || line[i] != fenceChar) return false;
  size_t n = 0;
  while (i + n < line.size() && line[i + n] == fenceChar) ++n;
  if (n < minLen) return false;
  for (size_t j = i + n; j < line.size(); ++j) {
    if (line[j] != L' ' && line[j] != L'\t') return false;
  }
  return true;
}

bool isBlockquoteLine(const std::wstring& line) {
  size_t i = 0;
  size_t cols = 0;
  while (i < line.size() && cols < 4 && (line[i] == L' ' || line[i] == L'\t')) { cols += (line[i] == L'\t') ? 4 : 1; ++i; }
  return cols <= 3 && i < line.size() && line[i] == L'>';
}

std::wstring stripBlockquotePrefix(const std::wstring& line) {
  size_t i = 0;
  while (i < line.size() && (line[i] == L' ' || line[i] == L'\t')) ++i;
  if (i < line.size() && line[i] == L'>') ++i;
  if (i < line.size() && line[i] == L' ') ++i;
  return line.substr(i);
}

struct ListMarker {
  bool matched = false;
  bool ordered = false;
  int number = 1;
  size_t indent = 0;
  size_t content_col = 0;
  std::wstring rest;
};

ListMarker parseListMarker(const std::wstring& line) {
  ListMarker m;
  size_t i = 0;
  size_t cols = 0;
  while (i < line.size() && (line[i] == L' ' || line[i] == L'\t')) { cols += (line[i] == L'\t') ? 4 : 1; ++i; }
  m.indent = cols;
  if (i >= line.size()) return m;
  const size_t markerStart = i;
  if (line[i] == L'-' || line[i] == L'+' || line[i] == L'*') {
    m.ordered = false;
    ++i;
  } else if (line[i] >= L'0' && line[i] <= L'9') {
    int num = 0;
    size_t d = 0;
    while (i + d < line.size() && line[i + d] >= L'0' && line[i + d] <= L'9' && d < 9) { num = num * 10 + (line[i + d] - L'0'); ++d; }
    if (d == 0 || i + d >= line.size() || (line[i + d] != L'.' && line[i + d] != L')')) return m;
    m.ordered = true;
    m.number = num;
    i += d + 1;
  } else {
    return m;
  }
  // marker 后必须是空白或行尾；跳过空白后其列号即内容起始列
  if (i < line.size() && line[i] != L' ' && line[i] != L'\t') return m;
  while (i < line.size() && (line[i] == L' ' || line[i] == L'\t')) ++i;
  if (i == markerStart) return m;
  size_t contentCols = 0;
  for (size_t k = 0; k < i; ++k) contentCols += (line[k] == L'\t') ? 4 : 1;
  m.matched = true;
  m.content_col = contentCols;
  m.rest = line.substr(i);
  return m;
}

std::wstring trimLeadingSpaces(std::wstring_view s) {
  size_t i = 0;
  while (i < s.size() && (s[i] == L' ' || s[i] == L'\t')) ++i;
  return std::wstring(s.substr(i));
}

bool lineHasTablePipe(const std::wstring& s) {
  for (size_t i = 0; i < s.size(); ++i) {
    if (s[i] == L'\\') { ++i; continue; }
    if (s[i] == L'|') return true;
  }
  return false;
}

std::vector<std::wstring> splitTableCells(const std::wstring& line) {
  std::wstring s = trimWs(line);
  if (!s.empty() && s.front() == L'|') s.erase(s.begin());
  if (!s.empty() && s.back() == L'|') {
    // 只有尾部未转义才剔除
    size_t bs = 0;
    for (size_t k = s.size() - 1; k > 0 && s[k - 1] == L'\\'; --k) ++bs;
    if ((bs & 1u) == 0) s.pop_back();
  }
  std::vector<std::wstring> cells;
  std::wstring cur;
  bool inCode = false;
  for (size_t i = 0; i < s.size(); ++i) {
    const wchar_t c = s[i];
    if (c == L'\\' && i + 1 < s.size()) { cur.push_back(c); cur.push_back(s[++i]); continue; }
    if (c == L'`') { inCode = !inCode; cur.push_back(c); continue; }
    if (c == L'|' && !inCode) { cells.push_back(trimWs(cur)); cur.clear(); continue; }
    cur.push_back(c);
  }
  cells.push_back(trimWs(cur));
  if (!cells.empty() && cells.back().empty()) cells.pop_back();
  return cells;
}

bool parseTableDelimiter(const std::wstring& line, std::vector<Align>& aligns) {
  if (!lineHasTablePipe(line) && line.find(L'|') == std::wstring::npos) return false;
  auto cells = splitTableCells(line);
  if (cells.empty()) return false;
  std::vector<Align> out;
  for (const auto& raw : cells) {
    std::wstring c = trimWs(raw);
    if (c.empty()) return false;
    bool left = false, right = false;
    if (!c.empty() && c.front() == L':') { left = true; c.erase(c.begin()); }
    if (!c.empty() && c.back() == L':') { right = true; c.pop_back(); }
    if (c.empty()) return false;
    for (wchar_t ch : c) if (ch != L'-') return false;
    out.push_back(left && right ? Align::Center : left ? Align::Left : right ? Align::Right : Align::None);
  }
  aligns = std::move(out);
  return !aligns.empty();
}

bool matchLinkDefinition(const std::wstring& line, std::wstring& label, std::wstring& url) {
  size_t i = 0, cols = 0;
  while (i < line.size() && cols < 4 && (line[i] == L' ' || line[i] == L'\t')) { cols += (line[i] == L'\t') ? 4 : 1; ++i; }
  if (cols > 3 || i >= line.size() || line[i] != L'[') return false;
  const size_t labelStart = ++i;
  size_t close = std::wstring::npos;
  int depth = 1;
  for (; i < line.size(); ++i) {
    if (line[i] == L'\\') { ++i; continue; }
    if (line[i] == L'[') ++depth;
    else if (line[i] == L']' && --depth == 0) { close = i; break; }
  }
  if (close == std::wstring::npos || close + 1 >= line.size() || line[close + 1] != L':') return false;
  label = std::wstring_view(line).substr(labelStart, close - labelStart);
  if (trimWs(label).empty()) return false;
  size_t j = close + 2;
  while (j < line.size() && (line[j] == L' ' || line[j] == L'\t')) ++j;
  if (j >= line.size()) return false;
  if (line[j] == L'<') {
    const size_t endAngle = line.find(L'>', j + 1);
    if (endAngle == std::wstring::npos || endAngle == j + 1) return false;
    url = std::wstring_view(line).substr(j + 1, endAngle - (j + 1));
    return true;
  }
  url.clear();
  for (; j < line.size(); ++j) {
    const wchar_t c = line[j];
    if (c == L' ' || c == L'\t') break;
    if (c == L'\\' && j + 1 < line.size()) { url.push_back(line[++j]); continue; }
    url.push_back(c);
  }
  return !url.empty();
}
}  // namespace
void filterLinkDefinitions(const std::vector<std::wstring>& lines, LinkDefs& defs,
                           std::vector<std::wstring>& body) {
  bool inFence = false;
  wchar_t fenceChar = 0;
  size_t fenceLen = 0;
  for (const std::wstring& line : lines) {
    if (inFence) {
      body.push_back(line);
      if (isFenceClose(line, fenceChar, fenceLen)) inFence = false;
      continue;
    }
    wchar_t fc = 0; size_t fl = 0; std::wstring info;
    if (parseFenceStart(line, fc, fl, info)) {
      inFence = true; fenceChar = fc; fenceLen = fl;
      body.push_back(line);
      continue;
    }
    std::wstring label, url;
    if (matchLinkDefinition(line, label, url)) {
      defs[normalizeLinkLabel(label)] = std::move(url);
      continue;
    }
    body.push_back(line);
  }
}
namespace {
bool startsNewBlock(const std::vector<std::wstring>& lines, size_t i) {
  if (i >= lines.size()) return true;
  const std::wstring& line = lines[i];
  if (isBlankLine(line)) return true;
  if (isBlockquoteLine(line)) return true;
  wchar_t fc = 0; size_t fl = 0; std::wstring info;
  if (parseFenceStart(line, fc, fl, info)) return true;
  int lvl = 0; std::wstring hc;
  if (parseHeadingLine(line, lvl, hc)) return true;
  if (isThematicBreakLine(line)) return true;
  if (parseListMarker(line).matched) return true;
  std::wstring trimmed = trimWs(line);
  if (startsWithW(trimmed, L"$$") || startsWithW(trimmed, L"\\[")) return true;
  if (i + 1 < lines.size() && lineHasTablePipe(line)) {
    std::vector<Align> a;
    if (parseTableDelimiter(lines[i + 1], a)) return true;
  }
  return false;
}
}  // namespace
std::vector<Block> parseBlocks(const std::vector<std::wstring>& lines, const LinkDefs& link_defs) {
  std::vector<Block> out;
  size_t i = 0;
  while (i < lines.size()) {
    if (isBlankLine(lines[i])) { ++i; continue; }
    const std::wstring& line = lines[i];

    if (isBlockquoteLine(line)) {
      std::vector<std::wstring> inner;
      while (i < lines.size() && isBlockquoteLine(lines[i])) {
        inner.push_back(stripBlockquotePrefix(lines[i]));
        ++i;
      }
      Block b; b.kind = BlockKind::Blockquote; b.children = parseBlocks(inner, link_defs);
      out.push_back(std::move(b));
      continue;
    }

    {
      wchar_t fenceChar = 0; size_t fenceLen = 0; std::wstring info;
      if (parseFenceStart(line, fenceChar, fenceLen, info)) {
        Block b; b.kind = BlockKind::CodeBlock; b.info = info;
        if (const size_t sp = info.find_first_of(L" \t"); sp != std::wstring::npos) b.language = info.substr(0, sp); else b.language = info;
        ++i;
        bool first = true;
        while (i < lines.size()) {
          if (isFenceClose(lines[i], fenceChar, fenceLen)) { ++i; break; }
          if (!first) b.code.push_back(L'\n');
          first = false;
          b.code += lines[i];
          ++i;
        }
        out.push_back(std::move(b));
        continue;
      }
    }

    {
      std::wstring trimmed = trimWs(line);
      if (startsWithW(trimmed, L"$$") || startsWithW(trimmed, L"\\[")) {
        const bool dollar = startsWithW(trimmed, L"$$");
        const std::wstring open = dollar ? L"$$" : L"\\[";
        const std::wstring close = dollar ? L"$$" : L"\\]";
        std::wstring content;
        if (trimmed.size() >= open.size() + close.size() && startsWithW(trimmed, open) && endsWithW(trimmed, close)) {
          content = trimWs(std::wstring_view(trimmed).substr(open.size(), trimmed.size() - open.size() - close.size()));
          ++i;
        } else {
          std::wstring firstRest = trimWs(std::wstring_view(trimmed).substr(open.size()));
          if (!firstRest.empty()) content = firstRest;
          ++i;
          while (i < lines.size()) {
            std::wstring t = trimWs(lines[i]);
            if (endsWithW(t, close) && t.size() >= close.size()) {
              std::wstring before = trimWs(std::wstring_view(t).substr(0, t.size() - close.size()));
              if (!content.empty() && !before.empty()) content.push_back(L'\n');
              content += before;
              ++i;
              break;
            }
            if (!content.empty()) content.push_back(L'\n');
            content += lines[i];
            ++i;
          }
          content = trimWs(content);
        }
        Block b; b.kind = BlockKind::MathBlock; b.code = std::move(content);
        out.push_back(std::move(b));
        continue;
      }
    }

    {
      int lvl = 0; std::wstring hc;
      if (parseHeadingLine(line, lvl, hc)) {
        Block b; b.kind = BlockKind::Heading; b.level = lvl;
        parseInline(hc, 0, hc.size(), 0, link_defs, b.inlines);
        out.push_back(std::move(b));
        ++i;
        continue;
      }
    }

    if (isThematicBreakLine(line)) {
      Block b; b.kind = BlockKind::ThematicBreak;
      out.push_back(std::move(b));
      ++i;
      continue;
    }

    if (i + 1 < lines.size() && lineHasTablePipe(line)) {
      std::vector<Align> aligns;
      if (parseTableDelimiter(lines[i + 1], aligns)) {
        auto header = splitTableCells(line);
        if (header.size() == aligns.size() && !header.empty()) {
          Block b; b.kind = BlockKind::Table; b.aligns = aligns;
          for (const auto& cell : header) {
            b.header.emplace_back();
            parseInline(cell, 0, cell.size(), 0, link_defs, b.header.back());
          }
          i += 2;
          while (i < lines.size() && !isBlankLine(lines[i]) && lineHasTablePipe(lines[i]) && !isBlockquoteLine(lines[i]) && !parseListMarker(lines[i]).matched) {
            auto cells = splitTableCells(lines[i]);
            std::vector<std::vector<InlineNode>> row;
            for (size_t c = 0; c < aligns.size(); ++c) {
              std::wstring cell = c < cells.size() ? cells[c] : std::wstring{};
              row.emplace_back();
              parseInline(cell, 0, cell.size(), 0, link_defs, row.back());
            }
            b.rows.push_back(std::move(row));
            ++i;
          }
          out.push_back(std::move(b));
          continue;
        }
      }
    }

    {
      ListMarker first = parseListMarker(line);
      if (first.matched) {
        Block list;
        list.kind = BlockKind::List;
        list.ordered = first.ordered;
        list.list_start = first.number;
        const bool ordered = first.ordered;
        const size_t base = first.indent;
        bool stop = false;
        while (i < lines.size()) {
          ListMarker m = parseListMarker(lines[i]);
          if (!m.matched || m.ordered != ordered || m.indent != base) break;
          std::wstring rest = m.rest;
          bool task = false, checked = false;
          if (rest.size() >= 3 && rest[0] == L'[' && rest[2] == L']' && (rest[1] == L' ' || rest[1] == L'x' || rest[1] == L'X')) {
            if (rest.size() == 3 || rest[3] == L' ' || rest[3] == L'\t') {
              task = true; checked = (rest[1] == L'x' || rest[1] == L'X');
              rest = rest.size() > 4 ? trimLeadingSpaces(std::wstring_view(rest).substr(4)) : std::wstring{};
            }
          }
          std::vector<std::wstring> itemLines;
          itemLines.push_back(rest);
          ++i;
          while (i < lines.size()) {
            if (isBlankLine(lines[i])) {
              size_t j = i + 1;
              while (j < lines.size() && isBlankLine(lines[j])) ++j;
              if (j >= lines.size()) { i = j; stop = true; break; }
              ListMarker nm = parseListMarker(lines[j]);
              size_t lead = leadingColumns(lines[j]);
              if (nm.matched && nm.indent == base && nm.ordered == ordered) { i = j; break; }
              if (lead > base) { itemLines.push_back(L""); ++i; continue; }
              i = j; stop = true; break;
            }
            ListMarker nm = parseListMarker(lines[i]);
            size_t lead = leadingColumns(lines[i]);
            if (lead <= base) {
              if (nm.matched && nm.indent == base && nm.ordered == ordered) break;
              stop = true; break;
            }
            size_t dedent = std::min(lead, m.content_col);
            itemLines.push_back(removeLeadingColumns(lines[i], dedent));
            ++i;
          }
          Block item;
          item.kind = BlockKind::ListItem;
          item.is_task = task;
          item.task_checked = checked;
          item.children = parseBlocks(itemLines, link_defs);
          list.children.push_back(std::move(item));
          if (stop) break;
        }
        out.push_back(std::move(list));
        continue;
      }
    }

    {
      std::vector<std::wstring> paraLines;
      paraLines.push_back(line);
      ++i;
      while (i < lines.size() && !isBlankLine(lines[i]) && !startsNewBlock(lines, i)) {
        paraLines.push_back(lines[i]);
        ++i;
      }
      std::wstring content;
      for (size_t k = 0; k < paraLines.size(); ++k) {
        if (k) content.push_back(L'\n');
        content += paraLines[k];
      }
      Block p; p.kind = BlockKind::Paragraph;
      parseInline(content, 0, content.size(), 0, link_defs, p.inlines);
      out.push_back(std::move(p));
    }
  }
  return out;
}
}  // namespace quote_detail
}  // namespace dsh::ui
