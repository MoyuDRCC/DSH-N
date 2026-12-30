#include "ui/model/sidebar_search_index.h"

#include "base/utf.h"
#include "compat/session_search_text.h"
#include "compat/session_store.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <cwctype>
#include <limits>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#ifdef _WIN32
#  ifndef NOMINMAX
#    define NOMINMAX
#  endif
#  include <windows.h>
#endif

namespace dsh::ui {

namespace {

using compat::foldSessionSearchMetadataText;
using compat::sessionSearchIsMetadataWordChar;
using compat::sessionSearchIsWhitespace;
using compat::sessionSearchUtf8ToUtf16;
using compat::stripSessionSearchMetadataText;

constexpr size_t kPhraseGap = 3;

bool isCjkOrIdeograph(char16_t ch) noexcept {
  const uint32_t c = static_cast<uint32_t>(ch);
  return (c >= 0x2E80u && c <= 0x9FFFu) || (c >= 0x3040u && c <= 0x30FFu) ||
         (c >= 0xAC00u && c <= 0xD7AFu) || (c >= 0xF900u && c <= 0xFAFFu);
}

bool isWordSeparator(char16_t ch) noexcept {
  if (isCjkOrIdeograph(ch)) return false;
  const uint32_t c = static_cast<uint32_t>(ch);
  if (c < 0x80u) return !std::isalnum(static_cast<unsigned char>(ch));
  if (std::iswspace(static_cast<wchar_t>(ch))) return true;
  return (c >= 0x2000u && c <= 0x206Fu) || (c >= 0x3000u && c <= 0x303Fu) ||
         (c >= 0xFF00u && c <= 0xFF0Fu) || (c >= 0xFF1Au && c <= 0xFF20u) ||
         (c >= 0xFF3Bu && c <= 0xFF40u) || (c >= 0xFF5Bu && c <= 0xFF65u);
}

// 词首判定：串首、分隔符后、驼峰大写边界、数字字母交界或 CJK 字符。
bool isWordStartAt(std::u16string_view raw, size_t i) noexcept {
  if (i >= raw.size()) return false;
  if (i == 0) return true;
  const wchar_t cur = static_cast<wchar_t>(raw[i]);
  const wchar_t prev = static_cast<wchar_t>(raw[i - 1]);
  if (isCjkOrIdeograph(raw[i])) return true;
  if (isWordSeparator(raw[i - 1]) && !isWordSeparator(raw[i])) return true;
  if (std::iswlower(prev) && std::iswupper(cur)) return true;
  if (std::iswdigit(prev) != std::iswdigit(cur) && !isWordSeparator(raw[i])) return true;
  return false;
}

// 词首起跳的模糊子序列附加分 [0, 0.99]：优先连续字符与后续词首，未命中返回 -1。
double scoreFuzzyWordStart(std::u16string_view raw, std::u16string_view low,
                           std::u16string_view token) noexcept {
  if (token.empty() || low.size() < token.size()) return -1.0;
  constexpr size_t kMaxToken = 64;
  if (token.size() > kMaxToken) return -1.0;
  const std::u16string_view boundary_src = (raw.size() == low.size()) ? raw : low;
  const size_t m = token.size();
  const size_t n = low.size();

  std::array<size_t, kMaxToken> rightmost{};
  size_t scan = n;
  for (size_t k = m; k > 0; --k) {
    bool found = false;
    while (scan > 0) {
      --scan;
      if (low[scan] == token[k - 1]) { rightmost[k - 1] = scan; found = true; break; }
    }
    if (!found) return -1.0;
  }

  double best_bonus = -1.0;
  for (size_t start = 0; start <= rightmost[0]; ++start) {
    if (low[start] != token[0] || !isWordStartAt(boundary_src, start)) continue;
    size_t prev = start;
    size_t contiguous = 0;
    size_t word_starts = 1;
    bool ok = true;
    for (size_t ti = 1; ti < m; ++ti) {
      const size_t limit_pos = rightmost[ti];
      if (prev >= limit_pos) { ok = false; break; }
      if (prev + 1 <= limit_pos && low[prev + 1] == token[ti]) {
        ++prev;
        ++contiguous;
        if (isWordStartAt(boundary_src, prev)) ++word_starts;
        continue;
      }
      size_t ws_pos = std::u16string_view::npos;
      size_t any_pos = std::u16string_view::npos;
      for (size_t j = prev + 1; j <= limit_pos; ++j) {
        if (low[j] != token[ti]) continue;
        if (any_pos == std::u16string_view::npos) any_pos = j;
        if (isWordStartAt(boundary_src, j)) { ws_pos = j; break; }
      }
      if (ws_pos != std::u16string_view::npos) { prev = ws_pos; ++word_starts; }
      else if (any_pos != std::u16string_view::npos) prev = any_pos;
      else { ok = false; break; }
    }
    if (!ok) continue;
    const double m_d = static_cast<double>(m);
    const double compactness = m_d / static_cast<double>(prev - start + 1);
    const double contig_ratio = m > 1 ? static_cast<double>(contiguous) / static_cast<double>(m - 1) : 1.0;
    const double ws_ratio = static_cast<double>(word_starts) / m_d;
    const double bonus = std::clamp(0.45 * contig_ratio + 0.35 * compactness + 0.20 * ws_ratio, 0.0, 0.99);
    if (bonus > best_bonus) best_bonus = bonus;
  }
  return best_bonus;
}

struct FuzzyKey {
  std::u16string stripped;
  std::u16string folded;
};

struct ItemKeys {
  size_t row_index = 0;
  FuzzyKey title;
  FuzzyKey label;
  std::u16string id_folded;
};

FuzzyKey makeFuzzyKey(const std::u16string& raw) {
  if (raw.empty()) return {};
  FuzzyKey key;
  key.stripped = stripSessionSearchMetadataText(raw);
  key.folded = foldSessionSearchMetadataText(raw);
  return key;
}

double fuzzyKeyScore(const FuzzyKey& key, const std::u16string& term_folded) noexcept {
  if (key.folded.empty()) return 0.0;
  const size_t at = key.folded.find(term_folded);
  if (at == 0) return 4.0;
  if (at != std::u16string::npos) return 3.0;
  const double bonus = scoreFuzzyWordStart(key.stripped, key.folded, term_folded);
  return bonus >= 0.0 ? 2.0 + std::min(bonus, 0.99) : 0.0;
}

bool wordAt(std::u16string_view key, ptrdiff_t pos) noexcept {
  return pos >= 0 && static_cast<size_t>(pos) < key.size() &&
         sessionSearchIsMetadataWordChar(key[static_cast<size_t>(pos)]);
}

bool startsWithAt(std::u16string_view key, size_t pos, std::u16string_view term) noexcept {
  return pos <= key.size() && key.compare(pos, term.size(), term) == 0;
}

// 上游 wholeWord：term 至少出现一次且该次首尾均不落在更长单词内部。
bool wholeWord(std::u16string_view key, std::u16string_view term) noexcept {
  if (term.empty()) return false;
  for (size_t at = key.find(term); at != std::u16string_view::npos; at = key.find(term, at + 1)) {
    const bool opens = !sessionSearchIsMetadataWordChar(term.front()) ||
                       !wordAt(key, static_cast<ptrdiff_t>(at) - 1);
    const bool closes = !sessionSearchIsMetadataWordChar(term.back()) ||
                        !wordAt(key, static_cast<ptrdiff_t>(at + term.size()));
    if (opens && closes) return true;
  }
  return false;
}

// 上游 phrase：多词按顺序出现在同一 key 内，相邻词间隔不超过 3 个非词字符。
bool phrase(std::u16string_view key, const std::vector<std::u16string>& terms) {
  if (terms.empty()) return false;
  const std::u16string& first = terms[0];
  for (size_t at = key.find(first); at != std::u16string_view::npos; at = key.find(first, at + 1)) {
    size_t end = at + first.size();
    bool joined = true;
    for (size_t ti = 1; ti < terms.size(); ++ti) {
      const std::u16string& term = terms[ti];
      bool term_ok = false;
      for (size_t gap = 0; gap <= kPhraseGap; ++gap) {
        if (gap > 0 && wordAt(key, static_cast<ptrdiff_t>(end + gap - 1))) { term_ok = false; break; }
        if (startsWithAt(key, end + gap, term)) { end += gap + term.size(); term_ok = true; break; }
      }
      if (!term_ok) { joined = false; break; }
    }
    if (joined) return true;
  }
  return false;
}

bool isVisibleRow(const SessionListRow& row, SessionFilterMode filter_mode) {
  if (compat::isHiddenChildOrigin(row.origin) || row.blank) return false;
  if (filter_mode == SessionFilterMode::Active && row.archived) return false;
  if (filter_mode == SessionFilterMode::Archived && !row.archived) return false;
  return true;
}

std::vector<std::u16string> splitTermsU16(std::wstring_view query, bool fold) {
  std::vector<std::u16string> out;
  const std::u16string u16 = sessionSearchUtf8ToUtf16(utf::wideToUtf8(std::wstring(query)));
  size_t i = 0;
  while (i < u16.size()) {
    while (i < u16.size()) {
      uint32_t cp = u16[i];
      if (!sessionSearchIsWhitespace(cp)) break;
      ++i;
    }
    if (i >= u16.size()) break;
    const size_t start = i;
    while (i < u16.size() && !sessionSearchIsWhitespace(static_cast<uint32_t>(u16[i]))) ++i;
    std::u16string token = u16.substr(start, i - start);
    if (fold) token = foldSessionSearchMetadataText(token);
    if (!token.empty()) out.push_back(std::move(token));
  }
  return out;
}

}  // namespace

std::wstring normalizeSearchTextWide(std::wstring_view sv) {
  if (sv.empty()) return {};
#ifdef _WIN32
  const int src_len = static_cast<int>(sv.size());
  constexpr DWORD kFlags = LCMAP_LOWERCASE | LCMAP_HALFWIDTH;
  const int need = LCMapStringEx(LOCALE_NAME_INVARIANT, kFlags, sv.data(), src_len, nullptr, 0,
                                 nullptr, nullptr, 0);
  if (need > 0) {
    std::wstring out(static_cast<size_t>(need), L'\0');
    const int wrote = LCMapStringEx(LOCALE_NAME_INVARIANT, kFlags, sv.data(), src_len, out.data(), need,
                                    nullptr, nullptr, 0);
    if (wrote > 0) {
      out.resize(static_cast<size_t>(wrote));
      return out;
    }
  }
#endif
  std::wstring out;
  out.reserve(sv.size());
  for (wchar_t ch : sv) out.push_back(static_cast<wchar_t>(std::towlower(ch)));
  return out;
}

std::vector<std::wstring> tokenizeSearchQueryWide(std::wstring_view query) {
  std::vector<std::wstring> tokens;
  size_t i = 0;
  while (i < query.size()) {
    while (i < query.size() && std::iswspace(query[i])) ++i;
    if (i >= query.size()) break;
    size_t j = i;
    while (j < query.size() && !std::iswspace(query[j])) ++j;
    tokens.push_back(normalizeSearchTextWide(query.substr(i, j - i)));
    i = j;
  }
  return tokens;
}

SidebarSearchResultSet rankSidebarSearchMatches(
    const std::vector<SessionListRow>& sessions,
    std::wstring_view query,
    SessionFilterMode filter_mode,
    bool remote_has_more,
    size_t limit) {
  SidebarSearchResultSet out;
  const std::vector<std::u16string> term_folded = splitTermsU16(query, true);
  if (limit == 0) { out.has_more = remote_has_more; return out; }

  // TextSearchIndex 的 build 列表按 updatedAt 降序、id 升序（orderByRecency）。
  std::vector<size_t> visible_indices;
  for (size_t i = 0; i < sessions.size(); ++i) {
    if (isVisibleRow(sessions[i], filter_mode)) visible_indices.push_back(i);
  }
  std::sort(visible_indices.begin(), visible_indices.end(), [&](size_t a, size_t b) {
    if (sessions[a].modified_ms != sessions[b].modified_ms) return sessions[a].modified_ms > sessions[b].modified_ms;
    return sessions[a].id < sessions[b].id;
  });

  std::vector<ItemKeys> items(visible_indices.size());
  for (size_t k = 0; k < visible_indices.size(); ++k) {
    const auto& row = sessions[visible_indices[k]];
    items[k].row_index = visible_indices[k];
    items[k].title = makeFuzzyKey(sessionSearchUtf8ToUtf16(utf::wideToUtf8(row.title)));
    items[k].label = makeFuzzyKey(sessionSearchUtf8ToUtf16(utf::wideToUtf8(row.workspace_label)));
    items[k].id_folded = foldSessionSearchMetadataText(sessionSearchUtf8ToUtf16(row.id));
  }

  // 先按 TextSearchIndex 的全词 AND 与 termScore 求和排序（平分保持 build 列表序），再分 tier。
  std::vector<std::pair<double, size_t>> scored;
  for (size_t k = 0; k < items.size(); ++k) {
    double total = 0.0;
    bool all_hit = true;
    for (const auto& tf : term_folded) {
      const double s = std::max({fuzzyKeyScore(items[k].title, tf),
                                 fuzzyKeyScore(items[k].label, tf),
                                 items[k].id_folded.find(tf) != std::u16string::npos ? 1.0 : 0.0});
      if (s <= 0.0) { all_hit = false; break; }
      total += s;
    }
    if (all_hit) scored.emplace_back(total, k);
  }
  std::stable_sort(scored.begin(), scored.end(), [](const auto& a, const auto& b) {
    return a.first > b.first;
  });

  std::vector<size_t> phrases, words, partial, fuzzy;
  for (const auto& [score, k] : scored) {
    (void)score;
    const ItemKeys& it = items[k];
    const std::array<std::u16string, 3> keys = {it.title.folded, it.label.folded, it.id_folded};
    const bool all_substring = term_folded.empty() || std::all_of(term_folded.begin(), term_folded.end(),
        [&](const std::u16string& tf) {
          return std::any_of(keys.begin(), keys.end(), [&](const std::u16string& key) {
            return key.find(tf) != std::u16string::npos;
          });
        });
    if (term_folded.empty() || !all_substring) {
      fuzzy.push_back(it.row_index);
      continue;
    }
    const bool is_phrase = term_folded.size() > 1 &&
        std::any_of(keys.begin(), keys.end(), [&](const std::u16string& key) { return phrase(key, term_folded); });
    if (is_phrase) { phrases.push_back(it.row_index); continue; }
    const bool is_words = std::all_of(term_folded.begin(), term_folded.end(), [&](const std::u16string& tf) {
      return std::any_of(keys.begin(), keys.end(), [&](const std::u16string& key) { return wholeWord(key, tf); });
    });
    if (is_words) words.push_back(it.row_index);
    else partial.push_back(it.row_index);
  }

  // deriveSearchResults：literal(phrases→words) → remote(content 到达序) → partial → fuzzy；Map 去重保首次位置。
  std::vector<size_t> literal = phrases;
  literal.insert(literal.end(), words.begin(), words.end());
  std::vector<size_t> tail = partial;
  tail.insert(tail.end(), fuzzy.begin(), fuzzy.end());

  std::vector<size_t> ordered;
  std::unordered_map<std::string, size_t> pos_of;
  auto orderedSet = [&](size_t idx) {
    const std::string& id = sessions[idx].id;
    auto it = pos_of.find(id);
    if (it != pos_of.end()) { ordered[it->second] = idx; return; }
    pos_of.emplace(id, ordered.size());
    ordered.push_back(idx);
  };

  for (size_t idx : literal) {
    orderedSet(idx);
    if (ordered.size() > limit) break;
  }

  std::vector<size_t> remote_rows;
  for (size_t idx : visible_indices) {
    if (sessions[idx].search_rank >= 0 || !sessions[idx].search_snippet.empty()) remote_rows.push_back(idx);
  }
  std::sort(remote_rows.begin(), remote_rows.end(), [&](size_t a, size_t b) {
    const int ra = sessions[a].search_rank >= 0 ? sessions[a].search_rank : std::numeric_limits<int>::max();
    const int rb = sessions[b].search_rank >= 0 ? sessions[b].search_rank : std::numeric_limits<int>::max();
    if (ra != rb) return ra < rb;
    if (sessions[a].modified_ms != sessions[b].modified_ms) return sessions[a].modified_ms > sessions[b].modified_ms;
    return sessions[a].id < sessions[b].id;
  });
  std::unordered_set<std::string> content_ids;
  for (size_t idx : remote_rows) {
    if (content_ids.contains(sessions[idx].id)) continue;
    content_ids.insert(sessions[idx].id);
    if (ordered.size() <= limit) orderedSet(idx);
  }

  for (size_t idx : tail) {
    if (ordered.size() > limit) break;
    orderedSet(idx);
  }

  out.has_more = remote_has_more || ordered.size() > limit;
  const size_t take = std::min(ordered.size(), limit);
  out.items.reserve(take);
  for (size_t i = 0; i < take; ++i) {
    const size_t idx = ordered[i];
    out.items.push_back({idx, 0.0, !content_ids.contains(sessions[idx].id)});
  }
  return out;
}

}  // namespace dsh::ui
