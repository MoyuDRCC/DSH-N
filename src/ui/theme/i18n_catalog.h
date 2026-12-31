#pragma once

#include <filesystem>
#include <shared_mutex>
#include <string>
#include <string_view>
#include <unordered_map>

namespace dsh::ui {

// 8 个内置语种（zh / en / ja / es / fr / de / ru / pt）的 UI 翻译目录：
// - zh 与 en 零哈希查表直返传入的源字面量；
// - 其余 6 语种查内嵌词典（94 个命名空间 + desktop 主壳分组，
//   按英文/中文源文匹配，并辅以 DSH-N 既有/改写文案到内置键的有限对照；未命中回退英文）；
// - 仍优先加载 $DSH_HOME/locales/<lang>.json 覆盖/扩展英文源文词条。
class I18nCatalog {
public:
  static I18nCatalog& shared();

  void configure(const std::filesystem::path& dsh_home, std::string_view lang_code);
  const std::string& activeLang() const noexcept { return active_lang_; }
  std::string activeLangCopy() const;
  bool isChinese() const noexcept { return is_zh_; }

  // 现有双语文法入口：根据中英文字面量返回当前语种译文，未命中时回退英文。
  // 返回的 view 指向内部表（或传入字面量），再次 configure() 后失效，调用方不得长期保存。
  std::wstring_view translate(const wchar_t* zh, const wchar_t* en) const;
  // 锁内复制结果：后台线程/语言切换并发时避免返回的内部视图失效。
  std::wstring translateCopy(const wchar_t* zh, const wchar_t* en) const;
  // 按内置词典的命名空间与 key 取译文：当前语种 → en → common → key 依次回退。
  std::wstring translateKey(std::string_view ns, std::string_view key) const;

private:
  // 投影层/后台线程也会通过注入的 tr 读词表，configure 在语言切换时重建词表。
  mutable std::shared_mutex mu_;
  struct TransparentWHash {
    using is_transparent = void;
    size_t operator()(std::wstring_view sv) const noexcept { return std::hash<std::wstring_view>{}(sv); }
  };
  struct TransparentWEq {
    using is_transparent = void;
    bool operator()(std::wstring_view a, std::wstring_view b) const noexcept { return a == b; }
  };
  using WideTable = std::unordered_map<std::wstring, std::wstring, TransparentWHash, TransparentWEq>;

  // 用内置词典为当前非中英语种重建英文/中文源文索引。
  void rebuildBuiltinPhrases();
  std::wstring_view translateUnlocked(const wchar_t* zh, const wchar_t* en) const;

  std::filesystem::path dsh_home_;
  std::string active_lang_ = "zh-CN";
  std::string builtin_lang_ = "zh";  // 归一化后的 8 个内置语种前缀之一；外部语种为空
  bool is_zh_ = true;
  bool is_en_ = false;
  WideTable external_overrides_;       // $DSH_HOME/locales JSON 的覆盖/扩展词条（按英文源文）
  WideTable builtin_by_en_;            // 英文源文唯一对应的内置译文
  WideTable builtin_ambiguous_en_;     // 同英文源文多译文时的确定性首选
  WideTable builtin_ambiguous_pair_;   // 同英文多译文时，按 (英文源文, 中文源文) 定位同一 key 的译文
  WideTable builtin_by_zh_;            // 英文未命中时，按中文源文回退的内置译文（只收唯一译文）
  WideTable builtin_dshn_aliases_;     // DSH-N 既有/改写 (英文, 中文) 源文对到内置词典键的静态对照译文
  WideTable builtin_dshn_translations_;  // 内置词典无源文的 DSH-N 自有 (英文, 中文) 源文对的六语种内置译文
};

// 将 UTF-8 双语源文对按当前界面语言解析：插件 manifest/schema 等以 std::string 存储的双语文案统一走此入口。
// 缺失一侧时用另一侧兜底；未命中词典时沿用 translate 的回退（非中英回退英文）。
std::wstring translateUtf8Pair(const std::string& zh, const std::string& en);

}  // namespace dsh::ui
