// 右侧工作台与对话中的 Markdown 文件链接解析、路径规范化与编码辅助
#include "ui/state/dock_file_ops.h"

#include "base/utf.h"

#include <cwctype>

namespace dsh::ui {

namespace {

bool isAsciiAlphaW(wchar_t c) noexcept {
  return (c >= L'a' && c <= L'z') || (c >= L'A' && c <= L'Z');
}

bool isAsciiDigitW(wchar_t c) noexcept {
  return c >= L'0' && c <= L'9';
}

bool isExplicitFilePathW(std::wstring_view s) noexcept {
  if (s.empty()) return false;
  if (s[0] == L'/' || s[0] == L'\\') return true;
  if (s.size() >= 2 && s[0] == L'.' && (s[1] == L'/' || s[1] == L'\\')) return true;
  if (s.size() >= 3 && s[0] == L'.' && s[1] == L'.' && (s[2] == L'/' || s[2] == L'\\')) return true;
  if (s.size() >= 3 && isAsciiAlphaW(s[0]) && s[1] == L':' && (s[2] == L'/' || s[2] == L'\\')) return true;
  return false;
}

bool startsWithCiW(std::wstring_view s, std::wstring_view prefix) noexcept {
  if (s.size() < prefix.size()) return false;
  for (size_t i = 0; i < prefix.size(); ++i) {
    if (std::towlower(s[i]) != std::towlower(prefix[i])) return false;
  }
  return true;
}

int hexDigitVal(char c) noexcept {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
  if (c >= 'A' && c <= 'F') return 10 + (c - 'A');
  return -1;
}

std::optional<std::wstring> decodePercentPath(std::wstring_view raw) {
  const std::string u8 = utf::wideToUtf8(raw);
  std::string out;
  out.reserve(u8.size());
  for (size_t i = 0; i < u8.size(); ++i) {
    if (u8[i] == '%') {
      if (i + 2 >= u8.size()) return std::nullopt;
      const int hi = hexDigitVal(u8[i + 1]);
      const int lo = hexDigitVal(u8[i + 2]);
      if (hi < 0 || lo < 0) return std::nullopt;
      out.push_back(static_cast<char>((hi << 4) | lo));
      i += 2;
    } else {
      out.push_back(u8[i]);
    }
  }
  std::wstring decoded = utf::utf8ToWide(out);
  for (wchar_t c : decoded) {
    if (static_cast<uint32_t>(c) < 0x20u || c == 0x7Fu) return std::nullopt;
  }
  return decoded;
}

// 解析 #L24 或 #L24-L30 片段行号
size_t parseHashLineFragment(std::wstring_view frag) noexcept {
  if (frag.size() < 2 || (frag[0] != L'L' && frag[0] != L'l')) return 0;
  size_t i = 1;
  size_t line = 0;
  while (i < frag.size() && isAsciiDigitW(frag[i])) {
    line = line * 10 + static_cast<size_t>(frag[i] - L'0');
    if (line > 10'000'000u) return 0;
    ++i;
  }
  if (line == 0) return 0;
  if (i == frag.size()) return line;
  if (frag[i] != L'-') return 0;
  ++i;
  if (i < frag.size() && (frag[i] == L'L' || frag[i] == L'l')) ++i;
  size_t end_line = 0;
  const size_t digits_start = i;
  while (i < frag.size() && isAsciiDigitW(frag[i])) {
    end_line = end_line * 10 + static_cast<size_t>(frag[i] - L'0');
    if (end_line > 10'000'000u) return 0;
    ++i;
  }
  if (i != frag.size() || i == digits_start || end_line < line) return 0;
  return line;
}

// 解析并剥离路径末尾的 :24 / :24:5 / :24-30 行号后缀（保留 Windows 盘符冒号）；
// matched_suffix 区分“是否识别到行号语法”与“行号数值是否合法”
size_t stripColonLineSuffix(std::wstring& path, bool* matched_suffix = nullptr) {
  if (matched_suffix) *matched_suffix = false;
  if (path.size() < 3) return 0;
  const size_t last_sep = path.find_last_of(L"/\\");
  const size_t min_colon = (last_sep == std::wstring::npos) ? 1u : (last_sep + 1u);

  size_t end = path.size();
  size_t pos = end;
  while (pos > min_colon && isAsciiDigitW(path[pos - 1])) --pos;
  if (pos == end || pos <= min_colon) return 0;

  size_t line_colon = std::wstring::npos;
  size_t line_num = 0;
  size_t second_num = 0;
  bool is_range = false;
  bool overflow = false;

  if (path[pos - 1] == L':') {
    const size_t c1 = pos - 1;
    size_t p2 = c1;
    while (p2 > min_colon && isAsciiDigitW(path[p2 - 1])) --p2;
    if (p2 < c1 && p2 > min_colon && path[p2 - 1] == L':') {
      line_colon = p2 - 1;
      for (size_t k = p2; k < c1; ++k) {
        line_num = line_num * 10 + static_cast<size_t>(path[k] - L'0');
        if (line_num > 10'000'000u) {
          overflow = true;
          break;
        }
      }
    } else {
      line_colon = c1;
      for (size_t k = pos; k < end; ++k) {
        line_num = line_num * 10 + static_cast<size_t>(path[k] - L'0');
        if (line_num > 10'000'000u) {
          overflow = true;
          break;
        }
      }
    }
  } else if (path[pos - 1] == L'-') {
    is_range = true;
    for (size_t k = pos; k < end; ++k) {
      second_num = second_num * 10 + static_cast<size_t>(path[k] - L'0');
      if (second_num > 10'000'000u) {
        overflow = true;
        break;
      }
    }
    const size_t dash = pos - 1;
    size_t p2 = dash;
    while (p2 > min_colon && isAsciiDigitW(path[p2 - 1])) --p2;
    if (p2 == dash || p2 <= min_colon || path[p2 - 1] != L':') return 0;
    line_colon = p2 - 1;
    for (size_t k = p2; k < dash; ++k) {
      line_num = line_num * 10 + static_cast<size_t>(path[k] - L'0');
      if (line_num > 10'000'000u) {
        overflow = true;
        break;
      }
    }
  } else {
    return 0;
  }

  // 避免把 Windows 盘符 C: 当成行号冒号
  if (line_colon == 1 && isAsciiAlphaW(path[0])) return 0;
  if (line_colon == 0) return 0;
  if (matched_suffix) *matched_suffix = true;
  path.erase(line_colon);
  if (overflow || line_num == 0 || (is_range && second_num < line_num)) return 0;
  return line_num;
}

bool hasNonFileUriScheme(std::wstring_view dest) noexcept {
  if (isExplicitFilePathW(dest)) return false;
  const size_t colon = dest.find(L':');
  if (colon == std::wstring_view::npos || colon == 0) return false;
  if (!isAsciiAlphaW(dest[0])) return false;
  for (size_t i = 1; i < colon; ++i) {
    const wchar_t c = dest[i];
    const bool ok = isAsciiAlphaW(c) || isAsciiDigitW(c) || c == L'+' || c == L'-' || c == L'.';
    if (!ok) return false;
  }
  // 冒号前带扩展名点（如 main.cpp:42 / main.cpp:0）且后接行号语法时视为本地文件，避免把 tel:12345 误判为文件
  if (dest.substr(0, colon).find(L'.') != std::wstring_view::npos) {
    std::wstring probe(dest);
    bool matched_suffix = false;
    (void)stripColonLineSuffix(probe, &matched_suffix);
    if (matched_suffix) return false;
  }
  return true;
}

}  // namespace

std::optional<ParsedFileLink> parseMarkdownFileLink(std::wstring_view raw_url, bool remote_posix) {
  size_t b = 0;
  size_t e = raw_url.size();
  while (b < e && std::iswspace(raw_url[b])) ++b;
  while (e > b && std::iswspace(raw_url[e - 1])) --e;
  if (b >= e) return std::nullopt;
  std::wstring_view trimmed = raw_url.substr(b, e - b);

  const size_t hash = trimmed.find(L'#');
  std::wstring_view dest = (hash == std::wstring_view::npos) ? trimmed : trimmed.substr(0, hash);
  const std::wstring_view frag = (hash == std::wstring_view::npos) ? std::wstring_view{} : trimmed.substr(hash + 1);
  if (dest.empty() || dest.find(L'?') != std::wstring_view::npos) return std::nullopt;

  // 处理 file:// 协议前缀（兼容 file:///E:/... 与 file://localhost/...）
  bool from_file_uri = false;
  if (startsWithCiW(dest, L"file://")) {
    from_file_uri = true;
    dest.remove_prefix(7);
    if (startsWithCiW(dest, L"localhost/")) {
      dest.remove_prefix(9);
    }
  } else if (hasNonFileUriScheme(dest)) {
    return std::nullopt;
  }

  auto decoded = decodePercentPath(dest);
  if (!decoded || decoded->empty()) return std::nullopt;
  std::wstring path = std::move(*decoded);

  if (from_file_uri && !remote_posix) {
    // file:///C:/foo -> C:/foo
    if (path.size() >= 3 && path[0] == L'/' && isAsciiAlphaW(path[1]) && path[2] == L':') {
      path.erase(0, 1);
    }
  }

  size_t line = 0;
  if (hash != std::wstring_view::npos) {
    line = parseHashLineFragment(frag);
  } else {
    line = stripColonLineSuffix(path);
  }
  if (path.empty()) return std::nullopt;

  return ParsedFileLink{std::move(path), line};
}

std::wstring normalizeFileLookupKey(std::wstring_view raw) {
  std::wstring out;
  out.reserve(raw.size());
  for (wchar_t c : raw) {
    wchar_t nc = (c == L'\\') ? L'/' : c;
#if defined(_WIN32)
    nc = static_cast<wchar_t>(std::towlower(nc));
#endif
    out.push_back(nc);
  }
  while (out.starts_with(L"./")) out.erase(0, 2);
  while (out.size() > 1 && out.back() == L'/') out.pop_back();
  return out;
}

std::wstring extractFileLeafName(std::wstring_view path) {
  const size_t pos = path.find_last_of(L"\\/");
  if (pos != std::wstring_view::npos && pos + 1 < path.size()) {
    return std::wstring(path.substr(pos + 1));
  }
  return std::wstring(path);
}

bool hasFileExtension(std::wstring_view leaf) noexcept {
  const size_t dot = leaf.find_last_of(L'.');
  return dot != std::wstring_view::npos && dot > 0 && dot + 1 < leaf.size();
}

std::wstring encodeFileLinkUrl(std::wstring_view path, size_t line) {
  std::wstring out;
  out.reserve(path.size() + 16);
  for (wchar_t c : path) {
    if (c == L'%') out.append(L"%25");
    else if (c == L'#') out.append(L"%23");
    else if (c == L'?') out.append(L"%3F");
    else out.push_back(c);
  }
  if (line > 0) {
    out.append(L"#L");
    out.append(std::to_wstring(line));
  }
  return out;
}

}  // namespace dsh::ui
