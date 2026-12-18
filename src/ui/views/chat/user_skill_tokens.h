#pragma once

#include "el/widgets/rich_text.h"

#include <algorithm>
#include <cwctype>
#include <string>
#include <utility>
#include <vector>

namespace dsh::ui {

// 对齐原版 ui-skill skillReferenceRule：仅将原文中独立成词、且已由本步 skill-invocation 确认的 /name
// 装饰为蓝色可点击内联引用；字面不符（/123、路径、紧贴文字的 /word 等）保持普通文本。
// 至少命中一个技能 token 时返回完整片段序列，否则返回空向量交由普通文本路径渲染。
inline std::vector<el::ui::RichSpan> splitUserSkillTokens(const std::wstring& text,
                                                          const std::vector<std::wstring>& skill_names,
                                                          el::Color accent) {
  std::vector<el::ui::RichSpan> spans;
  if (skill_names.empty()) return spans;
  auto is_ws = [](wchar_t ch) { return std::iswspace(static_cast<wint_t>(ch)) != 0; };
  auto is_word = [](wchar_t ch) {
    return (ch >= L'a' && ch <= L'z') || (ch >= L'A' && ch <= L'Z') ||
           (ch >= L'0' && ch <= L'9') || ch == L'_' || ch == L'-';
  };
  bool matched = false;
  size_t plain_start = 0;
  size_t i = 0;
  while (i < text.size()) {
    if (text[i] != L'/' || (i > 0 && !is_ws(text[i - 1]))) {
      ++i;
      continue;
    }
    size_t j = i + 1;
    while (j < text.size() && is_word(text[j])) ++j;
    if (j == i + 1 || (j < text.size() && !is_ws(text[j]))) {
      ++i;
      continue;
    }
    const std::wstring name = text.substr(i + 1, j - i - 1);
    if (std::find(skill_names.begin(), skill_names.end(), name) == skill_names.end()) {
      i = j;
      continue;
    }
    if (i > plain_start) {
      el::ui::RichSpan plain;
      plain.text = text.substr(plain_start, i - plain_start);
      spans.push_back(std::move(plain));
    }
    el::ui::RichSpan token;
    token.text = text.substr(i, j - i);
    token.fg = accent;
    token.mono = true;
    token.weight = 500;
    token.linkKey = name;
    spans.push_back(std::move(token));
    matched = true;
    i = j;
    plain_start = j;
  }
  if (!matched) return {};
  if (plain_start < text.size()) {
    el::ui::RichSpan tail;
    tail.text = text.substr(plain_start);
    spans.push_back(std::move(tail));
  }
  return spans;
}

}  // namespace dsh::ui
