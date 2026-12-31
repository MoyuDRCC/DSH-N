#pragma once

#include "base/utf.h"
#include "plugin/services/connector_account_service.h"
#include "ui/theme/i18n_catalog.h"

#include <initializer_list>
#include <string>
#include <string_view>
#include <utility>

namespace dsh::ui {

// 将常规模板里的 {key} 占位符替换为调用方提供的文本
inline void replaceWidePlaceholders(std::wstring& text,
                                    std::initializer_list<std::pair<std::wstring_view, std::wstring_view>> args) {
  for (const auto& [key, value] : args) {
    const std::wstring token = L"{" + std::wstring(key) + L"}";
    for (size_t pos = 0; (pos = text.find(token, pos)) != std::wstring::npos; pos += value.size()) {
      text.replace(pos, token.size(), value.data(), value.size());
    }
  }
}

// ctrl->tr 的模板版：先按当前语种取译文，再替换 {key} 占位符
inline std::wstring trFormat(const wchar_t* zh,
                             const wchar_t* en,
                             std::initializer_list<std::pair<std::wstring_view, std::wstring_view>> args = {}) {
  std::wstring out(I18nCatalog::shared().translate(zh, en));
  replaceWidePlaceholders(out, args);
  return out;
}

// 表格里的 std::wstring_view 源文对版本
inline std::wstring trFormat(std::wstring_view zh,
                             std::wstring_view en,
                             std::initializer_list<std::pair<std::wstring_view, std::wstring_view>> args = {}) {
  const std::wstring zh_copy(zh);
  const std::wstring en_copy(en);
  return trFormat(zh_copy.c_str(), en_copy.c_str(), args);
}

// LocalizedText 的多语解析：源文对交给统一 i18n 目录，模板参数在译文上替换
inline std::wstring resolveLocalizedText(const plugin::LocalizedText& text) {
  std::wstring out = translateUtf8Pair(text.zh, text.en);
  if (out.empty()) return out;
  for (const auto& [key, value] : text.args) {
    const std::wstring token = L"{" + utf::utf8ToWide(key) + L"}";
    const std::wstring arg = utf::utf8ToWide(value);
    for (size_t pos = 0; (pos = out.find(token, pos)) != std::wstring::npos; pos += arg.size()) {
      out.replace(pos, token.size(), arg);
    }
  }
  return out;
}

}  // namespace dsh::ui
