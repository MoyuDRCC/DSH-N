// 引用选区转 Markdown 的共享内部定义（解析与序列化分属不同 TU）。
#pragma once

#include "ui/model/quote_markdown.h"

#include <cstdint>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace dsh::ui::quote_detail {

// 行内样式位（与 Markdown AST 的 strong/em/strike 对应）
constexpr uint16_t kStrong = 1u << 0;
constexpr uint16_t kEm = 1u << 1;
constexpr uint16_t kStrike = 1u << 2;

inline bool isSpaceW(wchar_t c) {
  return c == L' ' || c == L'\t' || c == L'\r' || c == L'\n' || c == 0x00A0;
}

inline std::wstring normalizeNewlines(std::wstring_view s) {
  std::wstring out;
  out.reserve(s.size());
  for (size_t i = 0; i < s.size(); ++i) {
    if (s[i] == L'\r') {
      if (i + 1 < s.size() && s[i + 1] == L'\n') ++i;
      out.push_back(L'\n');
    } else {
      out.push_back(s[i]);
    }
  }
  return out;
}

inline std::wstring trimWs(std::wstring_view s) {
  size_t b = 0;
  size_t e = s.size();
  while (b < e && isSpaceW(s[b])) ++b;
  while (e > b && isSpaceW(s[e - 1])) --e;
  return std::wstring(s.substr(b, e - b));
}

inline std::vector<std::wstring> splitLines(const std::wstring& src) {
  std::vector<std::wstring> lines;
  size_t start = 0;
  while (start <= src.size()) {
    size_t nl = src.find(L'\n', start);
    if (nl == std::wstring::npos) { lines.push_back(src.substr(start)); break; }
    lines.push_back(src.substr(start, nl - start));
    start = nl + 1;
  }
  if (lines.size() == 1 && lines[0].empty()) lines.clear();
  return lines;
}

enum class InlineKind { Text, Code, Math, Link, Image, HardBreak, SoftBreak };
using LinkDefs = std::unordered_map<std::wstring, std::wstring>;

struct InlineNode {
  InlineKind kind = InlineKind::Text;
  std::wstring text;  // 渲染/平铺文本；Link 的文本由 children 展开
  std::wstring url;
  uint16_t style = 0;
  bool display_math = false;
  std::vector<InlineNode> children; // Link label
};

inline size_t inlineLength(const InlineNode& n) {
  switch (n.kind) {
    case InlineKind::Text:
    case InlineKind::Code:
    case InlineKind::Math:
    case InlineKind::Image:
      return n.text.size();
    case InlineKind::Link: {
      size_t len = 0;
      for (const auto& c : n.children) len += inlineLength(c);
      return len;
    }
    case InlineKind::HardBreak:
    case InlineKind::SoftBreak:
      return 1;
  }
  return 0;
}

inline void appendFlatten(const InlineNode& n, std::wstring& out) {
  switch (n.kind) {
    case InlineKind::Text:
    case InlineKind::Code:
    case InlineKind::Math:
    case InlineKind::Image:
      out += n.text;
      break;
    case InlineKind::Link:
      for (const auto& c : n.children) appendFlatten(c, out);
      break;
    case InlineKind::HardBreak:
    case InlineKind::SoftBreak:
      out.push_back(n.kind == InlineKind::HardBreak ? L'\n' : L' ');
      break;
  }
}

inline std::wstring flattenInlines(const std::vector<InlineNode>& nodes) {
  std::wstring out;
  for (const auto& n : nodes) appendFlatten(n, out);
  return out;
}

enum class Align { None, Left, Center, Right };
enum class BlockKind { Paragraph, Heading, CodeBlock, MathBlock, Blockquote, List, ListItem, Table, ThematicBreak };

struct Block {
  BlockKind kind = BlockKind::Paragraph;
  int level = 0;
  std::wstring language;
  std::wstring info;
  std::wstring code;
  std::vector<InlineNode> inlines;
  std::vector<Block> children;
  bool ordered = false;
  int list_start = 1;
  bool is_task = false;
  bool task_checked = false;
  std::vector<Align> aligns;
  std::vector<std::vector<InlineNode>> header;
  std::vector<std::vector<std::vector<InlineNode>>> rows;
};

// 解析侧对序列化侧暴露的入口
void filterLinkDefinitions(const std::vector<std::wstring>& lines, LinkDefs& defs,
                           std::vector<std::wstring>& body);
std::vector<Block> parseBlocks(const std::vector<std::wstring>& lines, const LinkDefs& link_defs);

}  // namespace dsh::ui::quote_detail
