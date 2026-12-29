#include "ui/model/quote_markdown_internal.h"

#include <algorithm>
#include <set>
#include <utility>

namespace dsh::ui {
namespace quote_detail {
namespace {

// 扁平选区条目、Markdown 序列化与选区匹配。
// ---------------- 扁平可选区条目（与 elcpp Markdown 的平铺选区顺序一致） ----------------

struct WalkContext {
  bool in_list = false;
  int list_depth = 0;
  int list_ordinal = 1;
  bool list_ordered = false;
  bool list_task = false;
  bool task_checked = false;
  std::wstring list_path;
  std::wstring list_item_path;
  int quote_depth = 0;
  std::wstring quote_path;
};

struct Entry {
  enum class Kind { Paragraph, Heading, ListItemText, TableCell };
  Kind kind = Kind::Paragraph;
  std::vector<InlineNode> inlines;
  std::wstring text;
  int heading_level = 0;
  bool in_list = false;
  int list_depth = 0;
  bool list_ordered = false;
  int list_ordinal = 1;
  bool list_task = false;
  bool task_checked = false;
  std::wstring list_path;
  std::wstring list_item_path;
  int quote_depth = 0;
  std::wstring quote_path;
  const Block* table_block = nullptr;
  std::wstring table_path;
  int table_row = -1;
  int table_col = 0;
  size_t local_start = 0;
  size_t local_end = 0;
};

void collectEntries(const std::vector<Block>& blocks, const WalkContext& ctx,
                    std::vector<Entry>& out, uint32_t& idCounter);

void collectBlock(const Block& b, const WalkContext& ctx, std::vector<Entry>& out, uint32_t& idCounter) {
  switch (b.kind) {
      case BlockKind::Heading: {
        Entry e; e.kind = Entry::Kind::Heading; e.inlines = b.inlines; e.text = flattenInlines(b.inlines);
        e.heading_level = b.level;
        e.in_list = ctx.in_list; e.list_depth = ctx.list_depth; e.list_ordered = ctx.list_ordered;
        e.list_ordinal = ctx.list_ordinal; e.list_task = ctx.list_task; e.task_checked = ctx.task_checked;
        e.list_path = ctx.list_path; e.list_item_path = ctx.list_item_path;
        e.quote_depth = ctx.quote_depth; e.quote_path = ctx.quote_path;
        out.push_back(std::move(e));
        break;
      }
      case BlockKind::Paragraph: {
        if (b.inlines.size() == 1 && b.inlines[0].kind == InlineKind::Image) break;
        Entry e; e.kind = Entry::Kind::Paragraph; e.inlines = b.inlines; e.text = flattenInlines(b.inlines);
        e.in_list = ctx.in_list; e.list_depth = ctx.list_depth; e.list_ordered = ctx.list_ordered;
        e.list_ordinal = ctx.list_ordinal; e.list_task = ctx.list_task; e.task_checked = ctx.task_checked;
        e.list_path = ctx.list_path; e.list_item_path = ctx.list_item_path;
        e.quote_depth = ctx.quote_depth; e.quote_path = ctx.quote_path;
        out.push_back(std::move(e));
        break;
      }
      case BlockKind::CodeBlock:
      case BlockKind::MathBlock:
      case BlockKind::ThematicBreak:
        break;
      case BlockKind::Blockquote: {
        WalkContext n = ctx;
        n.quote_depth = ctx.quote_depth + 1;
        n.quote_path = L"Q" + std::to_wstring(++idCounter);
        collectEntries(b.children, n, out, idCounter);
        break;
      }
      case BlockKind::List: {
        const int thisDepth = ctx.list_path.empty() ? 0 : ctx.list_depth + 1;
        const std::wstring lp = L"L" + std::to_wstring(++idCounter);
        for (size_t idx = 0; idx < b.children.size(); ++idx) {
          const Block& item = b.children[idx];
          WalkContext ic = ctx;
          ic.in_list = true;
          ic.list_depth = thisDepth;
          ic.list_ordered = b.ordered;
          ic.list_ordinal = b.list_start + static_cast<int>(idx);
          ic.list_task = item.is_task;
          ic.task_checked = item.task_checked;
          ic.list_path = lp;
          ic.list_item_path = L"I" + std::to_wstring(++idCounter);
          bool firstParagraph = true;
          for (const Block& child : item.children) {
            if (firstParagraph && child.kind == BlockKind::Paragraph) {
              firstParagraph = false;
              Entry e; e.kind = Entry::Kind::ListItemText; e.inlines = child.inlines; e.text = flattenInlines(child.inlines);
              if (!e.text.empty()) {
                e.in_list = true; e.list_depth = ic.list_depth; e.list_ordered = ic.list_ordered;
                e.list_ordinal = ic.list_ordinal; e.list_task = ic.list_task; e.task_checked = ic.task_checked;
                e.list_path = ic.list_path; e.list_item_path = ic.list_item_path;
                e.quote_depth = ic.quote_depth; e.quote_path = ic.quote_path;
                out.push_back(std::move(e));
              }
              continue;
            }
            firstParagraph = false;
            collectBlock(child, ic, out, idCounter);
          }
        }
        break;
      }
      case BlockKind::ListItem:
        break;
      case BlockKind::Table: {
        const std::wstring tp = L"T" + std::to_wstring(++idCounter);
        auto pushCell = [&](const std::vector<InlineNode>& cell, int row, int col) {
          Entry e; e.kind = Entry::Kind::TableCell; e.inlines = cell; e.text = flattenInlines(cell);
          e.table_block = &b; e.table_path = tp; e.table_row = row; e.table_col = col;
          e.in_list = ctx.in_list; e.list_depth = ctx.list_depth; e.list_ordered = ctx.list_ordered;
          e.list_ordinal = ctx.list_ordinal; e.list_task = ctx.list_task; e.task_checked = ctx.task_checked;
          e.list_path = ctx.list_path; e.list_item_path = ctx.list_item_path;
          e.quote_depth = ctx.quote_depth; e.quote_path = ctx.quote_path;
          out.push_back(std::move(e));
        };
        for (size_t c = 0; c < b.header.size(); ++c) pushCell(b.header[c], -1, static_cast<int>(c));
        for (size_t r = 0; r < b.rows.size(); ++r) {
          for (size_t c = 0; c < b.rows[r].size(); ++c) pushCell(b.rows[r][c], static_cast<int>(r), static_cast<int>(c));
        }
        break;
      }
  }
}

void collectEntries(const std::vector<Block>& blocks, const WalkContext& ctx,
                    std::vector<Entry>& out, uint32_t& idCounter) {
  for (const Block& b : blocks) collectBlock(b, ctx, out, idCounter);
}

// ---------------- 行内选区序列化 ----------------

std::wstring escapeInlineText(std::wstring_view s) {
  std::wstring out;
  out.reserve(s.size() + 8);
  for (wchar_t c : s) {
    switch (c) {
      case L'\\': case L'*': case L'_': case L'`': case L'[': case L']': case L'~': case L'<': case L'>':
        out.push_back(L'\\');
        out.push_back(c);
        break;
      default:
        out.push_back(c);
        break;
    }
  }
  return out;
}

std::wstring escapeLinkTarget(const std::wstring& url) {
  std::wstring out;
  out.reserve(url.size() + 4);
  for (size_t i = 0; i < url.size(); ++i) {
    const wchar_t c = url[i];
    if (c == L'(' || c == L')') {
      size_t bs = 0;
      for (size_t k = i; k > 0 && url[k - 1] == L'\\'; --k) ++bs;
      if ((bs & 1u) == 0) out.push_back(L'\\');
    }
    out.push_back(c);
  }
  return out;
}

std::wstring applyStyleMarkers(std::wstring text, uint16_t style) {
  if (text.empty() || style == 0) return text;
  if (style & kStrike) text = L"~~" + text + L"~~";
  if (style & kEm) text = L"*" + text + L"*";
  if (style & kStrong) text = L"**" + text + L"**";
  return text;
}

std::wstring wrapCodeSpan(const std::wstring& content) {
  size_t maxRun = 0, run = 0;
  for (wchar_t c : content) {
    if (c == L'`') { ++run; maxRun = std::max(maxRun, run); }
    else run = 0;
  }
  const size_t fence = maxRun + 1;
  const bool pad = !content.empty() && (content.front() == L'`' || content.back() == L'`' || content.front() == L' ' || content.back() == L' ');
  std::wstring ticks(fence, L'`');
  return ticks + (pad ? L" " : L"") + content + (pad ? L" " : L"") + ticks;
}

std::wstring mathMarkdown(const InlineNode& n) {
  if (n.display_math) {
    if (n.text.find(L'\n') != std::wstring::npos) return L"$$\n" + n.text + L"\n$$";
    return L"$$" + n.text + L"$$";
  }
  return L"$" + n.text + L"$";
}

void serializeInlineRange(const std::vector<InlineNode>& nodes, size_t from, size_t to, std::wstring& out);

void serializeInlineWhole(const std::vector<InlineNode>& nodes, std::wstring& out) {
  size_t len = 0;
  for (const auto& n : nodes) len += inlineLength(n);
  serializeInlineRange(nodes, 0, len, out);
}

void serializeInlineRange(const std::vector<InlineNode>& nodes, size_t from, size_t to, std::wstring& out) {
  size_t pos = 0;
  for (const auto& n : nodes) {
    const size_t len = inlineLength(n);
    const size_t nStart = pos;
    const size_t nEnd = pos + len;
    pos = nEnd;
    if (to <= nStart) break;
    if (from >= nEnd) continue;
    switch (n.kind) {
      case InlineKind::Text: {
        const size_t lf = from > nStart ? from - nStart : 0;
        const size_t lt = std::min(to, nEnd) - nStart;
        if (lf >= lt) break;
        std::wstring piece = escapeInlineText(std::wstring_view(n.text).substr(lf, lt - lf));
        out += applyStyleMarkers(std::move(piece), n.style);
        break;
      }
      case InlineKind::Code: {
        std::wstring code = wrapCodeSpan(n.text);
        out += applyStyleMarkers(std::move(code), n.style);
        break;
      }
      case InlineKind::Math:
        out += mathMarkdown(n);
        break;
      case InlineKind::Image:
        out += L"![" + escapeInlineText(n.text) + L"](" + escapeLinkTarget(n.url) + L")";
        break;
      case InlineKind::Link: {
        std::wstring label;
        serializeInlineWhole(n.children, label);
        if (label.empty()) label = escapeInlineText(n.text);
        if (n.url.empty()) out += label;
        else out += L"[" + label + L"](" + escapeLinkTarget(n.url) + L")";
        break;
      }
      case InlineKind::HardBreak:
        out += L"\\\n";
        break;
      case InlineKind::SoftBreak:
        out.push_back(L' ');
        break;
    }
  }
}

std::wstring serializeInlineSlice(const std::vector<InlineNode>& nodes, size_t from, size_t to) {
  std::wstring out;
  serializeInlineRange(nodes, from, to, out);
  return out;
}

// ---------------- 表格序列化 ----------------

std::wstring escapeTablePipes(const std::wstring& s) {
  std::wstring out;
  out.reserve(s.size() + 4);
  for (size_t i = 0; i < s.size(); ++i) {
    if (s[i] == L'|') {
      size_t bs = 0;
      for (size_t k = i; k > 0 && s[k - 1] == L'\\'; --k) ++bs;
      if ((bs & 1u) == 0) out.push_back(L'\\');
      out.push_back(L'|');
    } else if (s[i] == L'\n') {
      out.push_back(L' ');
    } else {
      out.push_back(s[i]);
    }
  }
  return out;
}

std::wstring serializeTableCell(const std::vector<InlineNode>& inl) {
  std::wstring text;
  serializeInlineWhole(inl, text);
  return escapeTablePipes(trimWs(text));
}

std::wstring serializeTable(const Block& table, const std::set<int>& bodyRows) {
  const size_t cols = table.aligns.size();
  if (cols == 0) return {};
  std::wstring out;
  auto appendRow = [&](const std::vector<std::wstring>& cells) {
    out += L"| ";
    for (size_t c = 0; c < cols; ++c) {
      if (c) out += L" | ";
      out += c < cells.size() ? cells[c] : L"";
    }
    out += L" |\n";
  };
  std::vector<std::wstring> headerCells(cols);
  for (size_t c = 0; c < cols; ++c) if (c < table.header.size()) headerCells[c] = serializeTableCell(table.header[c]);
  appendRow(headerCells);
  out += L"|";
  for (size_t c = 0; c < cols; ++c) {
    switch (table.aligns[c]) {
      case Align::Left: out += L" :- |"; break;
      case Align::Center: out += L" :-: |"; break;
      case Align::Right: out += L" -: |"; break;
      case Align::None: out += L" - |"; break;
    }
  }
  out.push_back(L'\n');
  for (int r : bodyRows) {
    if (r < 0 || static_cast<size_t>(r) >= table.rows.size()) continue;
    std::vector<std::wstring> cells(cols);
    for (size_t c = 0; c < cols; ++c) if (c < table.rows[static_cast<size_t>(r)].size()) cells[c] = serializeTableCell(table.rows[static_cast<size_t>(r)][c]);
    appendRow(cells);
  }
  while (!out.empty() && out.back() == L'\n') out.pop_back();
  return out;
}

// ---------------- 块级序列化辅助 ----------------

std::wstring listMarkerOf(const Entry& e) {
  if (!e.in_list) return {};
  std::wstring m = e.list_ordered ? (std::to_wstring(e.list_ordinal) + L". ") : L"- ";
  if (e.list_task) m += e.task_checked ? L"[x] " : L"[ ] ";
  return m;
}

std::wstring headingPrefix(int level) {
  const int l = std::clamp(level, 1, 6);
  return std::wstring(static_cast<size_t>(l), L'#');
}

std::wstring prefixQuoteLines(const std::wstring& md, int depth) {
  if (depth <= 0) return md;
  std::wstring out;
  size_t start = 0;
  while (start <= md.size()) {
    size_t nl = md.find(L'\n', start);
    std::wstring line = md.substr(start, nl == std::wstring::npos ? std::wstring::npos : nl - start);
    if (!out.empty()) out.push_back(L'\n');
    std::wstring pref;
    for (int d = 0; d < depth; ++d) {
      pref += L">";
      if (d + 1 < depth || !line.empty()) pref += L" ";
    }
    out += pref + line;
    if (nl == std::wstring::npos) break;
    start = nl + 1;
  }
  return out;
}

struct SelectedEntry {
  const Entry* entry = nullptr;
  size_t from = 0;
  size_t to = 0;
  bool whole = false;
};

struct ListOutItem {
  int depth = 0;
  std::wstring marker;
  std::wstring text;
};

struct OutBlock {
  enum class Kind { Plain, List, Quote };
  Kind kind = Kind::Plain;
  std::wstring key;
  int quote_depth = 0;
  bool quote_in_list = false;
  int quote_list_depth = 0;
  std::wstring quote_list_item_path;
  std::wstring text;
  std::vector<ListOutItem> items;
  std::vector<std::wstring> quote_paras;
};

void appendPlainBlock(std::vector<OutBlock>& outs, std::wstring text) {
  if (text.empty()) return;
  OutBlock b; b.kind = OutBlock::Kind::Plain; b.text = std::move(text);
  outs.push_back(std::move(b));
}

void appendListItem(std::vector<OutBlock>& outs, int depth, std::wstring marker, std::wstring text) {
  if (text.empty()) return;
  if (outs.empty() || outs.back().kind != OutBlock::Kind::List) {
    OutBlock b; b.kind = OutBlock::Kind::List; outs.push_back(std::move(b));
  }
  outs.back().items.push_back(ListOutItem{depth, std::move(marker), std::move(text)});
}

void appendQuotePara(std::vector<OutBlock>& outs, const std::wstring& key, int depth, bool in_list,
                     int list_depth, const std::wstring& list_item_path, std::wstring text) {
  if (text.empty()) return;
  if (outs.empty() || outs.back().kind != OutBlock::Kind::Quote || outs.back().key != key) {
    OutBlock b; b.kind = OutBlock::Kind::Quote; b.key = key; b.quote_depth = depth;
    b.quote_in_list = in_list; b.quote_list_depth = list_depth; b.quote_list_item_path = list_item_path;
    outs.push_back(std::move(b));
  }
  outs.back().quote_paras.push_back(std::move(text));
}

std::wstring serializeSingleEntry(const SelectedEntry& sel) {
  const Entry& e = *sel.entry;
  std::wstring md = serializeInlineSlice(e.inlines, sel.from, sel.to);
  if (md.empty()) return {};
  if (e.kind == Entry::Kind::TableCell) return md;
  if (e.kind == Entry::Kind::ListItemText) {
    if (!sel.whole) return md;
    std::wstring line = listMarkerOf(e) + md;
    return e.quote_depth > 0 ? prefixQuoteLines(line, e.quote_depth) : line;
  }
  if (e.kind == Entry::Kind::Heading) {
    if (sel.whole) {
      std::wstring line = headingPrefix(e.heading_level) + L" " + md;
      return e.quote_depth > 0 ? prefixQuoteLines(line, e.quote_depth) : line;
    }
    return md;
  }
  if (e.quote_depth > 0 && sel.whole) return prefixQuoteLines(md, e.quote_depth);
  return md;
}

int listMarkerPrefixWidth(const std::wstring& marker) {
  const size_t sp = marker.find(L' ');
  return sp == std::wstring::npos ? 0 : static_cast<int>(sp + 1);
}

std::wstring serializeMultipleEntries(const std::vector<SelectedEntry>& selected) {
  std::vector<OutBlock> outs;
  std::set<const Block*> tables_done;
  std::set<std::wstring> selected_list_items;
  for (const SelectedEntry& sel : selected) {
    const Entry& e = *sel.entry;
    if (e.kind == Entry::Kind::TableCell) {
      if (e.table_block && tables_done.insert(e.table_block).second) {
        std::set<int> rows;
        for (const SelectedEntry& other : selected) {
          if (other.entry->kind == Entry::Kind::TableCell && other.entry->table_block == e.table_block && other.entry->table_row >= 0) rows.insert(other.entry->table_row);
        }
        appendPlainBlock(outs, serializeTable(*e.table_block, rows));
      }
      continue;
    }
    std::wstring md = serializeInlineSlice(e.inlines, sel.from, sel.to);
    if (md.empty()) continue;
    if (e.quote_depth > 0) {
      if (e.kind == Entry::Kind::ListItemText && sel.whole) md = listMarkerOf(e) + md;
      appendQuotePara(outs, e.quote_path, e.quote_depth, e.in_list, e.list_depth, e.list_item_path, std::move(md));
      continue;
    }
    if (e.kind == Entry::Kind::ListItemText) {
      selected_list_items.insert(e.list_item_path);
      std::wstring marker = sel.whole ? listMarkerOf(e) : std::wstring{};
      appendListItem(outs, e.list_depth, std::move(marker), std::move(md));
      continue;
    }
    if (e.kind == Entry::Kind::Heading && sel.whole) md = headingPrefix(e.heading_level) + L" " + md;
    appendPlainBlock(outs, std::move(md));
  }
  std::wstring result;
  for (size_t b = 0; b < outs.size(); ++b) {
    const OutBlock& ob = outs[b];
    std::wstring block;
    if (ob.kind == OutBlock::Kind::Plain) {
      block = ob.text;
    } else if (ob.kind == OutBlock::Kind::List) {
      // 嵌套缩进跟随父项标记宽度（"4. " 为 3 列，"- " 为 2 列，任务勾选框不计入）。
      std::vector<int> indents(ob.items.size(), 0);
      for (size_t k = 0; k < ob.items.size(); ++k) {
        const ListOutItem& it = ob.items[k];
        for (int p = static_cast<int>(k) - 1; p >= 0; --p) {
          if (ob.items[static_cast<size_t>(p)].depth == it.depth - 1) {
            indents[k] = indents[static_cast<size_t>(p)] + listMarkerPrefixWidth(ob.items[static_cast<size_t>(p)].marker);
            break;
          }
        }
        const int indent = indents[k];
        std::wstring itemOut;
        size_t start = 0;
        bool firstLine = true;
        while (start <= it.text.size()) {
          size_t nl = it.text.find(L'\n', start);
          std::wstring line = it.text.substr(start, nl == std::wstring::npos ? std::wstring::npos : nl - start);
          if (!firstLine) itemOut.push_back(L'\n');
          if (firstLine) itemOut += std::wstring(static_cast<size_t>(indent), L' ') + it.marker;
          else itemOut += std::wstring(static_cast<size_t>(indent + listMarkerPrefixWidth(it.marker)), L' ');
          itemOut += line;
          firstLine = false;
          if (nl == std::wstring::npos) break;
          start = nl + 1;
        }
        if (k) block.push_back(L'\n');
        block += itemOut;
      }
    } else {
      // 引用块：同一 blockquote 的多个段落用空引用行分隔
      std::wstring quoted;
      for (size_t p = 0; p < ob.quote_paras.size(); ++p) {
        if (p) quoted += L"\n" + std::wstring(static_cast<size_t>(ob.quote_depth), L'>') + (ob.quote_depth > 1 ? L" " : L"");
        std::wstring part = prefixQuoteLines(ob.quote_paras[p], ob.quote_depth);
        if (!part.empty()) quoted += (p ? L"\n" : L"") + part;
      }
      if (ob.quote_in_list && selected_list_items.contains(ob.quote_list_item_path)) {
        const int indent = 2 * (ob.quote_list_depth + 1);
        std::wstring indented;
        size_t start = 0;
        while (start <= quoted.size()) {
          size_t nl = quoted.find(L'\n', start);
          if (!indented.empty()) indented.push_back(L'\n');
          indented += std::wstring(static_cast<size_t>(indent), L' ');
          indented += quoted.substr(start, nl == std::wstring::npos ? std::wstring::npos : nl - start);
          if (nl == std::wstring::npos) break;
          start = nl + 1;
        }
        quoted = std::move(indented);
      }
      block = quoted;
    }
    if (block.empty()) continue;
    if (!result.empty()) result += L"\n\n";
    result += block;
  }
  return result;
}

//  squeezed 匹配把空白折叠后定位选区，容忍 elcpp 折行/软换行差异
std::wstring squeezeWhitespace(const std::wstring& s, std::vector<size_t>& map) {
  std::wstring out;
  map.clear();
  for (size_t i = 0; i < s.size(); ++i) {
    if (isSpaceW(s[i])) continue;
    out.push_back(s[i]);
    map.push_back(i);
  }
  return out;
}

bool findSelectionRange(const std::wstring& fullText, const std::wstring& selected, size_t& outStart, size_t& outEnd) {
  const size_t exact = fullText.find(selected);
  if (exact != std::wstring::npos) { outStart = exact; outEnd = exact + selected.size(); return true; }
  std::vector<size_t> fmap, smap;
  const std::wstring fs = squeezeWhitespace(fullText, fmap);
  const std::wstring ss = squeezeWhitespace(selected, smap);
  if (fs.empty() || ss.empty()) return false;
  const size_t p = fs.find(ss);
  if (p == std::wstring::npos) return false;
  outStart = fmap[p];
  outEnd = fmap[p + ss.size() - 1] + 1;
  return true;
}

const Block* findCodeBlockWithSelection(const std::vector<Block>& blocks, const std::wstring& sel, bool math) {
  for (const Block& b : blocks) {
    if (math && b.kind == BlockKind::MathBlock && !b.code.empty() && b.code.find(sel) != std::wstring::npos) return &b;
    if (!math && b.kind == BlockKind::CodeBlock && !b.code.empty() && b.code.find(sel) != std::wstring::npos) return &b;
    if (!b.children.empty()) {
      if (const Block* found = findCodeBlockWithSelection(b.children, sel, math)) return found;
    }
  }
  return nullptr;
}

// 整块选区源切片：MdBlock.sourceStart/End 已包含围栏代码、$$ 公式或图片语法，规范化换行与首尾空白即可引用
QuoteMarkdownResult sourceSliceToMarkdown(std::wstring_view raw_markdown,
                                          size_t source_start, size_t source_end, bool settled) {
  QuoteMarkdownResult result;
  if (source_start >= source_end || source_end > raw_markdown.size()) return result;
  const std::wstring md = trimWs(normalizeNewlines(raw_markdown.substr(source_start, source_end - source_start)));
  if (md.empty()) return result;
  result.markdown = md;
  result.has_settled_content = settled;
  return result;
}

std::wstring fenceForCode(const std::wstring& code, const std::wstring& info) {
  size_t maxRun = 0, run = 0;
  for (wchar_t c : code) {
    if (c == L'`') { ++run; maxRun = std::max(maxRun, run); } else run = 0;
  }
  const std::wstring fence(std::max<size_t>(3, maxRun + 1), L'`');
  return fence + info + L"\n" + code + L"\n" + fence;
}
}  // namespace
}  // namespace quote_detail

using namespace quote_detail;
QuoteMarkdownResult rangeToMarkdown(std::wstring_view raw_markdown,
                                    std::wstring_view selected_rendered_text,
                                    bool settled) {
  QuoteMarkdownResult result;
  const std::wstring selected = trimWs(normalizeNewlines(selected_rendered_text));
  if (selected.empty()) return result;
  const std::wstring raw = normalizeNewlines(raw_markdown);
  LinkDefs link_defs;
  std::vector<std::wstring> lines;
  filterLinkDefinitions(splitLines(raw), link_defs, lines);
  const std::vector<Block> blocks = parseBlocks(lines, link_defs);

  std::vector<Entry> entries;
  uint32_t idCounter = 0;
  collectEntries(blocks, WalkContext{}, entries, idCounter);
  std::wstring fullText;
  for (Entry& e : entries) {
    if (e.text.empty()) { e.local_start = e.local_end = fullText.size(); continue; }
    if (!fullText.empty()) fullText.push_back(L'\n');
    e.local_start = fullText.size();
    fullText += e.text;
    e.local_end = fullText.size();
  }

  size_t start = 0, endPos = 0;
  if (!fullText.empty() && findSelectionRange(fullText, selected, start, endPos)) {
    std::vector<SelectedEntry> selectedEntries;
    for (const Entry& e : entries) {
      if (e.text.empty()) continue;
      if (e.local_start >= endPos) break;
      if (e.local_end <= start) continue;
      const size_t f = start > e.local_start ? start - e.local_start : 0;
      const size_t t = endPos < e.local_end ? endPos - e.local_start : e.text.size();
      if (f < t) selectedEntries.push_back(SelectedEntry{&e, f, t, f == 0 && t == e.text.size()});
    }
    if (!selectedEntries.empty()) {
      std::wstring md = selectedEntries.size() == 1 ? serializeSingleEntry(selectedEntries[0]) : serializeMultipleEntries(selectedEntries);
      md = trimWs(normalizeNewlines(md));
      if (!md.empty()) {
        result.markdown = std::move(md);
        result.has_settled_content = settled;
        return result;
      }
    }
  }

  if (const Block* code = findCodeBlockWithSelection(blocks, selected, false)) {
    result.markdown = fenceForCode(selected, code->info);
    result.has_settled_content = settled;
    return result;
  }
  if (const Block* math = findCodeBlockWithSelection(blocks, selected, true)) {
    // 单行公式按内联 $$...$$ 保留；多行选区维持块级围栏。
    result.markdown = selected.find(L'\n') == std::wstring::npos ? (L"$$" + selected + L"$$") : (L"$$\n" + selected + L"\n$$");
    result.has_settled_content = settled;
    return result;
  }
  // 选区来自同一 Markdown 但解析未命中（例如被渲染器特殊处理的片段）：退化为纯文本仍可引用。
  result.markdown = selected;
  result.has_settled_content = settled;
  return result;
}

std::wstring normalizeUserQuote(std::wstring_view displayed_selection) {
  return trimWs(normalizeNewlines(displayed_selection));
}

std::wstring normalizeDetailQuote(std::wstring_view plain_selection) {
  return trimWs(normalizeNewlines(plain_selection));
}

std::wstring formatQuoteBlock(std::wstring_view markdown) {
  const std::wstring md = normalizeNewlines(markdown);
  if (md.empty()) return {};
  std::wstring out;
  size_t start = 0;
  bool first = true;
  while (start <= md.size()) {
    size_t nl = md.find(L'\n', start);
    const std::wstring line = md.substr(start, nl == std::wstring::npos ? std::wstring::npos : nl - start);
    if (!first) out.push_back(L'\n');
    out += L"> ";
    out += line;
    first = false;
    if (nl == std::wstring::npos) break;
    start = nl + 1;
  }
  return out;
}

QuoteSelectionResult resolveChatQuoteSelection(const std::vector<QuoteSelectionSlice>& slices) {
  QuoteSelectionResult result;
  if (slices.empty()) return result;
  for (const auto& s : slices) {
    if (s.streaming || !s.settled) return result;
  }
  int userCount = 0;
  bool hasUser = false;
  bool hasProse = false;
  for (const auto& s : slices) {
    if (s.kind == QuoteSourceKind::UserBubble) { hasUser = true; ++userCount; }
    else if (s.kind == QuoteSourceKind::AssistantProse) hasProse = true;
  }
  if (hasUser) {
    if (slices.size() != 1 || userCount != 1) return result;
    result.markdown = normalizeUserQuote(slices[0].selected_text);
    result.valid = !result.markdown.empty();
    result.has_settled_content = result.valid;
    return result;
  }
  if (hasProse) {
    std::wstring turn;
    bool firstTurn = true;
    std::vector<std::wstring> parts;
    for (const auto& s : slices) {
      if (s.kind != QuoteSourceKind::AssistantProse) continue;
      if (firstTurn) { turn = s.turn_key; firstTurn = false; }
      else if (s.turn_key != turn) return result;
      QuoteMarkdownResult one = s.whole_block
          ? sourceSliceToMarkdown(s.raw_markdown, s.source_start, s.source_end, true)
          : rangeToMarkdown(s.raw_markdown, s.selected_text, true);
      if (!one.markdown.empty()) parts.push_back(std::move(one.markdown));
    }
    if (parts.empty()) return result;
    std::wstring joined;
    for (size_t i = 0; i < parts.size(); ++i) {
      if (i) joined += L"\n\n";
      joined += parts[i];
    }
    result.markdown = std::move(joined);
    result.valid = !result.markdown.empty();
    result.has_settled_content = result.valid;
    return result;
  }
  // 纯详情块：同一 Turn 内退化为纯文本，保留换行与空行
  std::wstring turn = slices[0].turn_key;
  std::wstring joined;
  for (const auto& s : slices) {
    if (s.turn_key != turn) return result;
    const std::wstring piece = trimWs(normalizeNewlines(s.selected_text));
    if (piece.empty()) continue;
    if (!joined.empty()) joined.push_back(L'\n');
    joined += piece;
  }
  result.markdown = normalizeDetailQuote(joined);
  result.valid = !result.markdown.empty();
  result.has_settled_content = result.valid;
  return result;
}

}  // namespace dsh::ui
