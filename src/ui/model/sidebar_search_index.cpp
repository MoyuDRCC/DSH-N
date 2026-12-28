#include "ui/model/sidebar_search_index.h"

#include "compat/session_store.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <cwctype>
#include <limits>
#include <string>
#include <vector>

#ifdef _WIN32
#  ifndef NOMINMAX
#    define NOMINMAX
#  endif
#  include <windows.h>
#endif

namespace dsh::ui {

namespace {

bool isCjkOrIdeograph(wchar_t ch) noexcept {
  const uint32_t c = static_cast<uint32_t>(ch);
  return (c >= 0x2E80u && c <= 0x9FFFu) ||
         (c >= 0x3040u && c <= 0x30FFu) ||
         (c >= 0xAC00u && c <= 0xD7AFu) ||
         (c >= 0xF900u && c <= 0xFAFFu);
}

bool isWordSeparator(wchar_t ch) noexcept {
  if (isCjkOrIdeograph(ch)) return false;
  const uint32_t c = static_cast<uint32_t>(ch);
  if (c < 0x80u) {
    return !std::isalnum(static_cast<unsigned char>(c));
  }
  // 常见全角/Unicode 空白与标点作为分隔符；其余非 ASCII 字母在 C locale 下视为单词字符避免误切
  if (std::iswspace(ch)) return true;
  if ((c >= 0x2000u && c <= 0x206Fu) || (c >= 0x3000u && c <= 0x303Fu) || (c >= 0xFF00u && c <= 0xFF0Fu) ||
      (c >= 0xFF1Au && c <= 0xFF20u) || (c >= 0xFF3Bu && c <= 0xFF40u) || (c >= 0xFF5Bu && c <= 0xFF65u)) {
    return true;
  }
  return false;
}

// 判断原始字符串下标 i 是否为词首：首字符、分隔符后、驼峰大写边界或 CJK 字符本身
bool isWordStartAt(std::wstring_view raw, size_t i) noexcept {
  if (i >= raw.size()) return false;
  if (i == 0) return true;
  const wchar_t cur = raw[i];
  const wchar_t prev = raw[i - 1];
  if (isCjkOrIdeograph(cur)) return true;
  if (isWordSeparator(prev) && !isWordSeparator(cur)) return true;
  if (std::iswlower(prev) && std::iswupper(cur)) return true;
  if (std::iswdigit(prev) != std::iswdigit(cur) && !isWordSeparator(cur)) return true;
  return false;
}

// 词首起跳模糊子序列评分：返回 [0.0, 0.99] 附加分，未命中返回 -1.0
// 预先逆序计算每个 token 字符的最右可行位点 rightmost[ti]，防止优先跳词首导致后续字符无法匹配
double scoreFuzzyWordStart(std::wstring_view raw,
                           std::wstring_view low,
                           std::wstring_view token) noexcept {
  if (token.empty() || low.size() < token.size()) return -1.0;
  constexpr size_t kMaxStackToken = 64;
  if (token.size() > kMaxStackToken) return -1.0;
  const std::wstring_view boundary_src = (raw.size() == low.size()) ? raw : low;
  const size_t m = token.size();
  const size_t n = low.size();

  // 逆序求最右匹配界：栈上数组零堆分配，若整个子序列不存在则立即早退
  std::array<size_t, kMaxStackToken> rightmost{};
  size_t scan = n;
  for (size_t k = m; k > 0; --k) {
    const wchar_t want = token[k - 1];
    bool found = false;
    while (scan > 0) {
      --scan;
      if (low[scan] == want) {
        rightmost[k - 1] = scan;
        found = true;
        break;
      }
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
      const wchar_t want = token[ti];
      const size_t limit_pos = rightmost[ti];
      if (prev >= limit_pos) {
        ok = false;
        break;
      }
      // 优先紧邻连续字符，其次在可行上界内跳至后续词首，最后回退到普通子序列匹配
      if (prev + 1 <= limit_pos && low[prev + 1] == want) {
        ++prev;
        ++contiguous;
        if (isWordStartAt(boundary_src, prev)) ++word_starts;
        continue;
      }

      size_t ws_pos = std::wstring_view::npos;
      size_t any_pos = std::wstring_view::npos;
      for (size_t j = prev + 1; j <= limit_pos; ++j) {
        if (low[j] != want) continue;
        if (any_pos == std::wstring_view::npos) any_pos = j;
        if (isWordStartAt(boundary_src, j)) {
          ws_pos = j;
          break;
        }
      }
      if (ws_pos != std::wstring_view::npos) {
        prev = ws_pos;
        ++word_starts;
      } else if (any_pos != std::wstring_view::npos) {
        prev = any_pos;
      } else {
        ok = false;
        break;
      }
    }

    if (!ok) continue;
    const size_t span = prev - start + 1;
    const double compactness = static_cast<double>(m) / static_cast<double>(span);
    const double contig_ratio = (m > 1)
                                    ? (static_cast<double>(contiguous) / static_cast<double>(m - 1))
                                    : 1.0;
    const double ws_ratio = static_cast<double>(word_starts) / static_cast<double>(m);
    const double bonus = std::clamp(0.45 * contig_ratio + 0.35 * compactness + 0.20 * ws_ratio, 0.0, 0.99);
    if (bonus > best_bonus) best_bonus = bonus;
  }
  return best_bonus;
}

// 对单个候选文本键按 Tier 4/3/2 评分（未命中返回 0.0）
double scoreTextField(std::wstring_view raw,
                      std::wstring_view low,
                      std::wstring_view token) noexcept {
  if (low.empty() || token.empty()) return 0.0;
  if (low.starts_with(token)) return 4.0;
  if (low.find(token) != std::wstring_view::npos) return 3.0;
  const double fuzzy_bonus = scoreFuzzyWordStart(raw, low, token);
  if (fuzzy_bonus >= 0.0) return 2.0 + fuzzy_bonus;
  return 0.0;
}

// ASCII Session ID 大小写无关子串匹配（Tier 1）
bool containsAsciiCi(std::string_view id, std::wstring_view token_low) noexcept {
  if (id.empty() || token_low.empty() || id.size() < token_low.size()) return false;
  for (wchar_t ch : token_low) {
    if (ch > 0x7Fu) return false;
  }
  const size_t m = token_low.size();
  for (size_t i = 0; i + m <= id.size(); ++i) {
    bool match = true;
    for (size_t j = 0; j < m; ++j) {
      const char c = static_cast<char>(std::tolower(static_cast<unsigned char>(id[i + j])));
      if (c != static_cast<char>(token_low[j])) {
        match = false;
        break;
      }
    }
    if (match) return true;
  }
  return false;
}

}  // namespace

std::wstring normalizeSearchTextWide(std::wstring_view sv) {
  if (sv.empty()) return {};
#ifdef _WIN32
  // Windows 使用 Invariant Locale 执行 Unicode 大小写折叠与全角转半角，规避 C locale 非 ASCII 失配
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
  for (wchar_t ch : sv) {
    out.push_back(static_cast<wchar_t>(std::towlower(ch)));
  }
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
  const auto tokens = tokenizeSearchQueryWide(query);
  if (tokens.empty() || limit == 0) return out;

  std::vector<SidebarSearchHit> local_hits;
  std::vector<size_t> remote_only_indices;

  for (size_t i = 0; i < sessions.size(); ++i) {
    const auto& row = sessions[i];
    if (compat::isHiddenChildOrigin(row.origin) || row.blank) continue;
    if (filter_mode == SessionFilterMode::Active && row.archived) continue;
    if (filter_mode == SessionFilterMode::Archived && !row.archived) continue;

    const std::wstring title_low = normalizeSearchTextWide(row.title);
    const std::wstring ws_low = normalizeSearchTextWide(row.workspace_label);

    double total_score = 0.0;
    bool all_matched = true;
    for (const auto& tok : tokens) {
      double tok_score = std::max(
          scoreTextField(row.title, title_low, tok),
          scoreTextField(row.workspace_label, ws_low, tok));
      if (tok_score <= 0.0 && containsAsciiCi(row.id, tok)) {
        tok_score = 1.0;
      }
      if (tok_score <= 0.0) {
        all_matched = false;
        break;
      }
      total_score += tok_score;
    }

    if (all_matched) {
      local_hits.push_back({i, total_score, true});
    } else if (!row.search_snippet.empty()) {
      remote_only_indices.push_back(i);
    }
  }

  auto local_cmp = [&](const SidebarSearchHit& a, const SidebarSearchHit& b) {
    if (a.score != b.score) return a.score > b.score;
    const auto& ra = sessions[a.session_index];
    const auto& rb = sessions[b.session_index];
    if (ra.modified_ms != rb.modified_ms) return ra.modified_ms > rb.modified_ms;
    return ra.id < rb.id;
  };
  if (local_hits.size() > limit) {
    std::partial_sort(local_hits.begin(), local_hits.begin() + static_cast<std::ptrdiff_t>(limit),
                      local_hits.end(), local_cmp);
  } else {
    std::sort(local_hits.begin(), local_hits.end(), local_cmp);
  }

  const size_t total_count = local_hits.size() + remote_only_indices.size();
  out.has_more = (total_count > limit) || remote_has_more;
  out.items.reserve(std::min(total_count, limit));

  const size_t local_take = std::min(local_hits.size(), limit);
  for (size_t i = 0; i < local_take; ++i) {
    out.items.push_back(local_hits[i]);
  }

  if (out.items.size() < limit && !remote_only_indices.empty()) {
    const size_t rem_need = limit - out.items.size();
    auto remote_cmp = [&](size_t ia, size_t ib) {
      const auto& ra = sessions[ia];
      const auto& rb = sessions[ib];
      const int rank_a = ra.search_rank >= 0 ? ra.search_rank : std::numeric_limits<int>::max();
      const int rank_b = rb.search_rank >= 0 ? rb.search_rank : std::numeric_limits<int>::max();
      if (rank_a != rank_b) return rank_a < rank_b;
      if (ra.modified_ms != rb.modified_ms) return ra.modified_ms > rb.modified_ms;
      return ra.id < rb.id;
    };
    if (remote_only_indices.size() > rem_need) {
      std::partial_sort(remote_only_indices.begin(),
                        remote_only_indices.begin() + static_cast<std::ptrdiff_t>(rem_need),
                        remote_only_indices.end(), remote_cmp);
    } else {
      std::sort(remote_only_indices.begin(), remote_only_indices.end(), remote_cmp);
    }
    const size_t rem_take = std::min(remote_only_indices.size(), rem_need);
    for (size_t i = 0; i < rem_take; ++i) {
      out.items.push_back({remote_only_indices[i], 0.0, false});
    }
  }
  return out;
}

}  // namespace dsh::ui
