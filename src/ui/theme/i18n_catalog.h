#pragma once

#include <filesystem>
#include <string>
#include <string_view>
#include <unordered_map>

namespace dsh::ui {

// 零侵入 gettext 风格 8 语种翻译目录（zh / en / ja / de / es / fr / pt / ru）：
// - zh 与 en 零哈希查表直返静态字面量；
// - 其余 6 语种优先加载 $DSH_HOME/locales/<lang>.json 外部译文表并回退内置常用 UI 词库。
class I18nCatalog {
public:
  static I18nCatalog& shared();

  void configure(const std::filesystem::path& dsh_home, std::string_view lang_code);
  const std::string& activeLang() const noexcept { return active_lang_; }
  bool isChinese() const noexcept { return is_zh_; }

  std::wstring_view translate(const wchar_t* zh, const wchar_t* en) const noexcept;

private:
  struct TransparentWHash {
    using is_transparent = void;
    size_t operator()(std::wstring_view sv) const noexcept { return std::hash<std::wstring_view>{}(sv); }
  };
  struct TransparentWEq {
    using is_transparent = void;
    bool operator()(std::wstring_view a, std::wstring_view b) const noexcept { return a == b; }
  };

  std::filesystem::path dsh_home_;
  std::string active_lang_ = "zh-CN";
  bool is_zh_ = true;
  bool is_en_ = false;
  std::unordered_map<std::wstring, std::wstring, TransparentWHash, TransparentWEq> entries_;
};

}  // namespace dsh::ui
