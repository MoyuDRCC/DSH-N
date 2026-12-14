#pragma once

#include "el/widgets/input.h"

#include <cwctype>
#include <string>
#include <string_view>
#include <unordered_set>
#include <vector>

namespace dsh::ui {

inline std::wstring toLowerWideRef(std::wstring_view s) {
  std::wstring out;
  out.reserve(s.size());
  for (wchar_t ch : s) out.push_back(static_cast<wchar_t>(std::towlower(static_cast<wint_t>(ch))));
  return out;
}

inline bool isTrailingProsePunct(wchar_t ch) noexcept {
  switch (ch) {
    case L'.': case L',': case L';': case L':': case L'!': case L'?':
    case L'\uFF0C': case L'\u3002': case L'\uFF1B': case L'\uFF1A': case L'\uFF01': case L'\uFF1F':
      return true;
    default:
      return false;
  }
}

// 对齐原版 ui-conversation/decorations.ts：仅高亮词表内 /指令|/技能、@session:<id> 与合法 @path，
// 排除 // 注释、/api/v1 路径、@Override 注解等普通正文；atomic=false 允许光标自由进入编辑
inline std::vector<el::ui::InputChipSpan> scanComposerInlineRefs(
    std::wstring_view draft,
    const std::unordered_set<std::wstring>& slash_lexicon,
    el::Color accent_color) {
  std::vector<el::ui::InputChipSpan> out;
  const size_t n = draft.size();
  size_t i = 0;
  while (i < n) {
    const wchar_t ch = draft[i];
    const bool at_boundary = (i == 0 || std::iswspace(static_cast<wint_t>(draft[i - 1])) != 0);
    if (!at_boundary || (ch != L'/' && ch != L'@')) {
      ++i;
      continue;
    }

    if (ch == L'/') {
      size_t j = i + 1;
      while (j < n && std::iswspace(static_cast<wint_t>(draft[j])) == 0) ++j;
      const size_t tok_len = j - i;
      if (tok_len >= 2 && !slash_lexicon.empty()) {
        const std::wstring_view body = draft.substr(i + 1, tok_len - 1);
        // 仅允许词表名称（不含路径斜杠与句末标点），与原版 SLASH_TOKEN_END_RE 一致
        bool valid_name = true;
        for (wchar_t c : body) {
          if (c == L'/' || c == L'\\' || c == L'.' || isTrailingProsePunct(c)) {
            valid_name = false;
            break;
          }
        }
        if (valid_name && slash_lexicon.contains(toLowerWideRef(body))) {
          el::ui::InputChipSpan sp{};
          sp.start = static_cast<int>(i);
          sp.length = static_cast<int>(tok_len);
          sp.textColor = accent_color;
          sp.atomic = false;
          out.push_back(sp);
        }
      }
      i = j;
      continue;
    }

    // '@' 引用：1) 引号路径 @"..."（不跨换行）
    if (i + 1 < n && draft[i + 1] == L'"') {
      size_t j = i + 2;
      while (j < n && draft[j] != L'"' && draft[j] != L'\n' && draft[j] != L'\r') ++j;
      if (j < n && draft[j] == L'"' && j > i + 2) {
        el::ui::InputChipSpan sp{};
        sp.start = static_cast<int>(i);
        sp.length = static_cast<int>(j - i + 1);
        sp.textColor = accent_color;
        sp.atomic = false;
        out.push_back(sp);
        i = j + 1;
        continue;
      }
      // 未闭合引号目录钻取：高亮至末级 '/'
      const size_t last_slash = draft.substr(i + 2, j - (i + 2)).rfind(L'/');
      if (last_slash != std::wstring_view::npos) {
        el::ui::InputChipSpan sp{};
        sp.start = static_cast<int>(i);
        sp.length = static_cast<int>(2 + last_slash + 1);
        sp.textColor = accent_color;
        sp.atomic = false;
        out.push_back(sp);
      }
      i = j;
      continue;
    }

    // '@' 引用：2) 普通词段（@session:<id> 或含 / \ . 的文件路径，剥离末尾标点）
    size_t j = i + 1;
    while (j < n && std::iswspace(static_cast<wint_t>(draft[j])) == 0) ++j;
    size_t end = j;
    while (end > i + 1 && isTrailingProsePunct(draft[end - 1])) --end;
    const std::wstring_view tok = draft.substr(i, end - i);
    const bool is_session_ref = tok.size() > 9 && tok.starts_with(L"@session:");
    const bool is_path_like =
        tok.size() >= 3 && (tok.find(L'/') != std::wstring_view::npos ||
                            tok.find(L'\\') != std::wstring_view::npos ||
                            tok.find(L'.') != std::wstring_view::npos);
    if (is_session_ref || is_path_like) {
      el::ui::InputChipSpan sp{};
      sp.start = static_cast<int>(i);
      sp.length = static_cast<int>(end - i);
      sp.textColor = accent_color;
      sp.atomic = false;
      out.push_back(sp);
    }
    i = j;
  }
  return out;
}

}  // namespace dsh::ui
