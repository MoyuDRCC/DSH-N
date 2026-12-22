#include "ui/theme/i18n_catalog.h"

#include "base/utf.h"
#include "compat/paths.h"

#include <nlohmann/json.hpp>

#include <cctype>
#include <fstream>
#include <map>
#include <set>
#include <utility>
#include <vector>

namespace dsh::ui {
namespace {

constexpr std::string_view kBuiltinLocales[] = {"zh", "en", "ja", "es", "fr", "de", "ru", "pt"};

std::string normalizeLangPrefix(std::string_view raw) {
  std::string out;
  for (char c : raw) {
    if (c == '-' || c == '_') break;
    if (c >= 'A' && c <= 'Z') out.push_back(static_cast<char>(c - 'A' + 'a'));
    else out.push_back(c);
  }
  return out;
}

bool isSafeLocaleToken(std::string_view tok) noexcept {
  if (tok.empty() || tok.size() > 32) return false;
  for (unsigned char c : tok) {
    if (!(std::isalnum(c) || c == '-' || c == '_')) return false;
  }
  return true;
}

bool isBuiltinLanguage(std::string_view pfx) noexcept {
  for (std::string_view lang : kBuiltinLocales) {
    if (lang == pfx) return true;
  }
  return false;
}

struct Rc4I18nBlob {
  const char* code;
  const char* const* chunks;
  size_t chunk_count;
};

// 静态嵌入的 rc.4 八语种完整命名空间词典（由构建期脚本从上游 locale.register 词典提取）。
#include "i18n_rc4_resources.inc"

struct StringLess {
  using is_transparent = void;
  bool operator()(std::string_view a, std::string_view b) const noexcept { return a < b; }
};
using Rc4Namespace = std::map<std::string, std::string, StringLess>;
using Rc4Dictionary = std::map<std::string, Rc4Namespace, StringLess>;

// 按语种懒加载并缓存内置词典：每个语种独立紧凑 JSON，只有被选中的语种才解码。
const Rc4Dictionary* rc4Dictionary(std::string_view lang) {
  static std::map<std::string, Rc4Dictionary, StringLess> cache;
  auto it = cache.find(lang);
  if (it != cache.end()) return it->second.empty() ? nullptr : &it->second;
  auto pos = cache.emplace(std::string(lang), Rc4Dictionary{}).first;
  const Rc4I18nBlob* blob = nullptr;
  for (const Rc4I18nBlob& candidate : kRc4I18nBlobs) {
    if (lang == candidate.code) {
      blob = &candidate;
      break;
    }
  }
  if (blob == nullptr) return nullptr;
  std::string raw;
  for (size_t i = 0; i < blob->chunk_count; ++i) raw.append(blob->chunks[i]);
  const nlohmann::json parsed = nlohmann::json::parse(raw, nullptr, false);
  if (!parsed.is_object()) return nullptr;
  Rc4Dictionary& table = pos->second;
  for (auto ns_it = parsed.begin(); ns_it != parsed.end(); ++ns_it) {
    if (!ns_it.value().is_object()) continue;
    Rc4Namespace entries;
    for (auto key_it = ns_it.value().begin(); key_it != ns_it.value().end(); ++key_it) {
      if (key_it.value().is_string()) entries.emplace(key_it.key(), key_it.value().get<std::string>());
    }
    if (!entries.empty()) table.emplace(ns_it.key(), std::move(entries));
  }
  return table.empty() ? nullptr : &table;
}

const std::string* findRc4Entry(const Rc4Dictionary& dict, std::string_view ns, std::string_view key) noexcept {
  auto ns_it = dict.find(ns);
  if (ns_it == dict.end()) return nullptr;
  auto value_it = ns_it->second.find(key);
  return value_it == ns_it->second.end() ? nullptr : &value_it->second;
}

struct DshnI18nAlias {
  const char* zh;
  const char* en;
  const char* ns;
  const char* key;
};

// DSH-N 既有/改写 tr(zh,en) 源文对到 rc.4 键的有限静态对照（值仍取 rc.4 原文，不新增用户可见文案）。
#include "i18n_dshn_aliases.inc"

// rc.4 无源文的 DSH-N 自有文案六语种译文（自造译文，保留 en 的首尾空白与末尾标点形状）。
struct DshnTranslation {
  const char* lang;
  const char* zh;
  const char* en;
  const char* text;
};
#include "i18n_dshn_translations.inc"

}  // namespace

I18nCatalog& I18nCatalog::shared() {
  static I18nCatalog instance;
  return instance;
}

void I18nCatalog::rebuildBuiltinPhrases() {
  const Rc4Dictionary* active = rc4Dictionary(builtin_lang_);
  const Rc4Dictionary* en = rc4Dictionary("en");
  const Rc4Dictionary* zh = rc4Dictionary("zh");
  if (active == nullptr || en == nullptr || zh == nullptr) return;

  // 按英文源文归并候选译文：唯一译文直接查表；多译文保留确定性首选，并记录同一 (英文, 中文) 源文对的译文用于消歧。
  std::map<std::string, std::string> first_by_en;
  std::map<std::pair<std::string, std::string>, std::string> first_pair;
  std::map<std::string, std::string> first_by_zh;
  std::set<std::string> ambiguous_en;
  std::set<std::string> ambiguous_zh;
  for (const auto& [ns, entries] : *active) {
    const auto en_ns = en->find(ns);
    const auto zh_ns = zh->find(ns);
    if (en_ns == en->end() || zh_ns == zh->end()) continue;
    for (const auto& [key, target] : entries) {
      const auto en_it = en_ns->second.find(key);
      const auto zh_it = zh_ns->second.find(key);
      if (en_it == en_ns->second.end() || zh_it == zh_ns->second.end()) continue;
      auto [en_pos, en_inserted] = first_by_en.emplace(en_it->second, target);
      if (!en_inserted && en_pos->second != target) ambiguous_en.insert(en_it->second);
      first_pair.emplace(std::make_pair(en_it->second, zh_it->second), target);
      auto [zh_pos, zh_inserted] = first_by_zh.emplace(zh_it->second, target);
      if (!zh_inserted && zh_pos->second != target) ambiguous_zh.insert(zh_it->second);
    }
  }
  for (const auto& [source, target] : first_by_en) {
    WideTable& dest = ambiguous_en.count(source) ? builtin_ambiguous_en_ : builtin_by_en_;
    dest.emplace(utf::utf8ToWide(source), utf::utf8ToWide(target));
  }
  for (const auto& [sources, target] : first_pair) {
    if (!ambiguous_en.count(sources.first)) continue;
    std::wstring key = utf::utf8ToWide(sources.first);
    key.push_back(L'\x1f');
    key += utf::utf8ToWide(sources.second);
    builtin_ambiguous_pair_.emplace(std::move(key), utf::utf8ToWide(target));
  }
  for (const auto& [source, target] : first_by_zh) {
    if (ambiguous_zh.count(source)) continue;
    builtin_by_zh_.emplace(utf::utf8ToWide(source), utf::utf8ToWide(target));
  }
  // 未唯一命中的 DSH-N 源文对：用有限静态对照定位到 rc.4 键，译文只取当前语种的 rc.4 原文。
  for (const DshnI18nAlias& alias : kDshnI18nAliases) {
    const std::string* translated = findRc4Entry(*active, alias.ns, alias.key);
    if (translated == nullptr) continue;
    std::wstring key = utf::utf8ToWide(alias.en);
    key.push_back(L'\x1f');
    key += utf::utf8ToWide(alias.zh);
    builtin_dshn_aliases_.emplace(std::move(key), utf::utf8ToWide(*translated));
  }
  // rc.4 词典没有的 DSH-N 自有文案：取内置的当前语种译文（查表优先级最低，不改写 rc.4 已有译文）。
  for (const DshnTranslation& tr : kDshnTranslations) {
    if (builtin_lang_ != tr.lang) continue;
    std::wstring key = utf::utf8ToWide(tr.en);
    key.push_back(L'\x1f');
    key += utf::utf8ToWide(tr.zh);
    builtin_dshn_translations_.emplace(std::move(key), utf::utf8ToWide(tr.text));
  }
}

void I18nCatalog::configure(const std::filesystem::path& dsh_home, std::string_view lang_code) {
  if (!dsh_home.empty()) dsh_home_ = dsh_home;
  active_lang_ = isSafeLocaleToken(lang_code) ? std::string(lang_code) : std::string("zh-CN");
  const std::string pfx = normalizeLangPrefix(active_lang_);
  is_zh_ = (pfx == "zh");
  is_en_ = (pfx == "en");
  builtin_lang_ = isBuiltinLanguage(pfx) ? pfx : std::string();
  external_overrides_.clear();
  builtin_by_en_.clear();
  builtin_ambiguous_en_.clear();
  builtin_ambiguous_pair_.clear();
  builtin_by_zh_.clear();
  builtin_dshn_aliases_.clear();
  builtin_dshn_translations_.clear();
  if (is_zh_ || is_en_) return;

  // 先装载 rc.4 内置译文，再以 $DSH_HOME/locales/<lang>.json 的英文源文词条覆盖/扩展。
  if (!builtin_lang_.empty()) rebuildBuiltinPhrases();
  if (dsh_home_.empty()) return;
  std::error_code ec;
  for (const std::string& tok : {active_lang_, pfx}) {
    if (!isSafeLocaleToken(tok)) continue;
    const std::filesystem::path p = dsh_home_ / "locales" / utf::utf8ToWide(tok + ".json");
    if (!std::filesystem::exists(compat::toNativeLongPath(p), ec)) continue;
    std::ifstream ifs(compat::toNativeLongPath(p), std::ios::binary);
    if (!ifs) continue;
    const auto j = nlohmann::json::parse(ifs, nullptr, false);
    if (!j.is_object()) continue;
    for (auto it = j.begin(); it != j.end(); ++it) {
      if (it.value().is_string()) {
        external_overrides_[utf::utf8ToWide(it.key())] = utf::utf8ToWide(it.value().get<std::string>());
      }
    }
    break;
  }
}

std::wstring_view I18nCatalog::translate(const wchar_t* zh, const wchar_t* en) const noexcept {
  if (is_zh_) return std::wstring_view(zh);
  const std::wstring_view en_sv(en);
  if (is_en_) return en_sv;

  // 外部 JSON 始终具有最高优先级；随后是唯一的内置英文匹配。
  if (auto it = external_overrides_.find(en_sv); it != external_overrides_.end()) return it->second;
  if (auto it = builtin_by_en_.find(en_sv); it != builtin_by_en_.end()) return it->second;

  const std::wstring_view zh_sv(zh);
  if (auto amb = builtin_ambiguous_en_.find(en_sv); amb != builtin_ambiguous_en_.end()) {
    // 同英文源文对应多处译文时，仅在 (英文, 中文) 同时相同的候选里取 rc.4 原文，避免跨 key 误配；否则取确定性首选。
    std::wstring pair_key(en_sv);
    pair_key.push_back(L'\x1f');
    pair_key += zh_sv;
    if (auto pair = builtin_ambiguous_pair_.find(pair_key); pair != builtin_ambiguous_pair_.end()) return pair->second;
    return amb->second;
  }
  // 英文源文完全未命中时，再用唯一中文源文兜底（歧义中文不猜测）；仍只返回 rc.4 已有译文。
  if (auto z = builtin_by_zh_.find(zh_sv); z != builtin_by_zh_.end()) return z->second;
  // 最后查 DSH-N 既有/改写文案的有限静态对照，再回退英文原文。
  if (!builtin_dshn_aliases_.empty()) {
    std::wstring alias_key(en_sv);
    alias_key.push_back(L'\x1f');
    alias_key += zh_sv;
    if (auto alias = builtin_dshn_aliases_.find(alias_key); alias != builtin_dshn_aliases_.end()) return alias->second;
  }
  // 最后查 DSH-N 自有文案的六语种内置译文；仍未命中才回退英文原文。
  if (!builtin_dshn_translations_.empty()) {
    std::wstring tr_key(en_sv);
    tr_key.push_back(L'\x1f');
    tr_key += zh_sv;
    if (auto tr = builtin_dshn_translations_.find(tr_key); tr != builtin_dshn_translations_.end()) return tr->second;
  }
  return en_sv;
}

std::wstring I18nCatalog::translateKey(std::string_view ns, std::string_view key) const {
  // 按 rc.4 的查找顺序：当前语种 → en 回退链查请求命名空间，再重复查 common，最后显示 key 本身。
  std::vector<const Rc4Dictionary*> chain;
  if (!builtin_lang_.empty()) {
    if (const Rc4Dictionary* active = rc4Dictionary(builtin_lang_)) chain.push_back(active);
    if (builtin_lang_ != "en") {
      if (const Rc4Dictionary* fallback = rc4Dictionary("en")) chain.push_back(fallback);
    }
  } else if (const Rc4Dictionary* fallback = rc4Dictionary("en")) {
    chain.push_back(fallback);
  }
  for (const Rc4Dictionary* dict : chain) {
    if (const std::string* value = findRc4Entry(*dict, ns, key)) return utf::utf8ToWide(*value);
  }
  static constexpr std::string_view kCommonNamespace = "common";
  for (const Rc4Dictionary* dict : chain) {
    if (const std::string* value = findRc4Entry(*dict, kCommonNamespace, key)) return utf::utf8ToWide(*value);
  }
  return utf::utf8ToWide(key);
}

}  // namespace dsh::ui
