#pragma once

#include <functional>
#include <string>
#include <string_view>

namespace dsh::ui {

// 投影层与聊天卡片共用的本地化回调：控制器注入 tr(zh,en)，模型层未注入时按 english 回退中/英。
using TrFn = std::function<std::wstring(const wchar_t*, const wchar_t*)>;

inline std::wstring trText(const TrFn& tr, bool english, const wchar_t* zh, const wchar_t* en) {
  if (tr) return tr(zh, en);
  return std::wstring(english ? en : zh);
}

// 用宽字符取值替换文案模板中的占位符（如 {name}/{title}/{first}）。
inline std::wstring replaceWideToken(std::wstring text,
                                      std::wstring_view token,
                                      std::wstring_view value) {
  if (token.empty()) return text;
  size_t pos = 0;
  while ((pos = text.find(token, pos)) != std::wstring::npos) {
    text.replace(pos, token.size(), value);
    pos += value.size();
  }
  return text;
}

inline std::wstring trTextSub(const TrFn& tr,
                              bool english,
                              const wchar_t* zh,
                              const wchar_t* en,
                              std::wstring_view token,
                              std::wstring_view value) {
  return replaceWideToken(trText(tr, english, zh, en), token, value);
}

}  // namespace dsh::ui
