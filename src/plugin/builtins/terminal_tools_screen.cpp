#include "plugin/builtins/terminal_tools_internal.h"

#include <algorithm>
#include <cctype>
#include <string>
#include <string_view>
#include <vector>

namespace dsh::plugin::terminal_detail {

// 判断输出尾部是否呈现交互式 Shell / REPL 提示符形态
bool looksLikePromptTail(std::string_view text) {
  if (text.empty()) return false;
  const size_t nl = text.rfind('\n');
  std::string_view last = (nl == std::string_view::npos) ? text : text.substr(nl + 1);
  // ConPTY PowerShell 持久会话默认使用单空格提示符
  if (nl != std::string_view::npos && last == " ") return true;
  while (!last.empty() && (last.back() == ' ' || last.back() == '\t' || last.back() == '\r')) {
    last.remove_suffix(1);
  }
  if (last.empty()) return false;
  const char back = last.back();
  if (back == '>' || back == '$' || back == '#' || back == '%' || back == '?') return true;
  if (last.ends_with(">>>") || last.ends_with("...") || last.ends_with("]:") || last.ends_with("):")) {
    return true;
  }
  if (back == ':' && last.size() <= 48) {
    std::string lower(last);
    std::transform(lower.begin(), lower.end(), lower.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return lower.find("password:") != std::string::npos || lower.find("passphrase:") != std::string::npos ||
           lower.find("enter ") != std::string::npos;
  }
  return false;
}

void trimTailToUtf8Bound(std::string& dst, size_t max_bytes, bool& truncated) {
  if (dst.size() <= max_bytes) return;
  truncated = true;
  size_t drop = dst.size() - max_bytes;
  while (drop < dst.size() && (static_cast<unsigned char>(dst[drop]) & 0xC0u) == 0x80u) ++drop;
  dst.erase(0, drop);
}

// 采用 2 倍高水位滞回裁剪保留最新尾部 UTF-8 字节，避免流式追加期高频 memmove
void appendTailBounded(std::string& dst, std::string_view chunk, bool& truncated,
                       size_t max_bytes) {
  if (chunk.empty()) return;
  dst.append(chunk);
  if (dst.size() > 2u * max_bytes) {
    trimTailToUtf8Bound(dst, max_bytes, truncated);
  }
}

// 按行分页裁剪终端文本（offset=0 为最新末尾，返回 [lineBegin, lineEnd] 1-based 闭区间）
UserTerminalScreenPage sliceNewestLines(std::string_view raw_text, int offset, int count, size_t max_bytes) {
  std::vector<std::string_view> lines;
  for (size_t pos = 0; pos <= raw_text.size();) {
    const size_t nl = raw_text.find('\n', pos);
    std::string_view ln = (nl == std::string_view::npos) ? raw_text.substr(pos) : raw_text.substr(pos, nl - pos);
    if (!ln.empty() && ln.back() == '\r') ln.remove_suffix(1);
    lines.push_back(ln);
    if (nl == std::string_view::npos) break;
    pos = nl + 1;
  }
  if (lines.size() == 1 && lines[0].empty()) lines.clear();

  UserTerminalScreenPage page;
  page.total_lines = static_cast<int>(lines.size());
  if (lines.empty()) return page;

  const int safe_off = std::clamp(offset, 0, page.total_lines);
  const int end_idx = std::max(0, page.total_lines - safe_off);
  const int start_idx = std::max(0, end_idx - std::max(1, count));
  page.line_begin = end_idx > start_idx ? (start_idx + 1) : 0;
  page.line_end = end_idx;

  std::string out;
  for (int i = start_idx; i < end_idx; ++i) {
    if (i > start_idx) out.push_back('\n');
    out.append(lines[static_cast<size_t>(i)]);
  }
  if (out.size() > max_bytes) {
    page.truncated = true;
    size_t drop = out.size() - max_bytes;
    while (drop < out.size() && (static_cast<unsigned char>(out[drop]) & 0xC0u) == 0x80u) ++drop;
    out.erase(0, drop);
  }
  page.text = std::move(out);
  return page;
}

std::string formatScreenPage(const UserTerminalScreenPage& page) {
  const std::string body = page.text.empty() ? "(empty screen)" : page.text;
  return body + "\n[lines: " + std::to_string(page.line_begin) + "-" +
         std::to_string(page.line_end) + " of " + std::to_string(page.total_lines) + "]" +
         (page.truncated ? "\n[output truncated]" : "");
}

}  // namespace dsh::plugin::terminal_detail
