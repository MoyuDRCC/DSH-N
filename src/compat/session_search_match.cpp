#include "compat/session_search_match.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <set>
#include <unordered_set>

namespace dsh::compat {

namespace {

#include "compat/session_search_unicode_ranges.inc"

constexpr size_t kTrigramLength = 3;
constexpr size_t kMaxTrigrams = 24;
constexpr size_t kTrackedOccurrences = 64;
constexpr size_t kPhraseGap = 3;

bool inWordRanges(uint32_t cp) {
  const size_t count = sizeof(kWordCharRanges) / sizeof(kWordCharRanges[0]);
  size_t lo = 0;
  size_t hi = count / 2;
  while (lo < hi) {
    const size_t mid = lo + (hi - lo) / 2;
    if (cp < kWordCharRanges[mid * 2]) hi = mid;
    else if (cp >= kWordCharRanges[mid * 2 + 1]) lo = mid + 1;
    else return true;
  }
  return false;
}

size_t codePointUnitsAt(std::u16string_view text, size_t at) {
  const uint16_t first = static_cast<uint16_t>(text[at]);
  if (first >= 0xD800u && first <= 0xDBFFu && at + 1 < text.size()) {
    const uint16_t second = static_cast<uint16_t>(text[at + 1]);
    if (second >= 0xDC00u && second <= 0xDFFFu) return 2;
  }
  return 1;
}

uint32_t codePointAtUnit(std::u16string_view text, size_t at) {
  const uint16_t first = static_cast<uint16_t>(text[at]);
  if (first >= 0xD800u && first <= 0xDBFFu && at + 1 < text.size()) {
    const uint16_t second = static_cast<uint16_t>(text[at + 1]);
    if (second >= 0xDC00u && second <= 0xDFFFu) {
      return 0x10000u + ((static_cast<uint32_t>(first) - 0xD800u) << 10) + (second - 0xDC00u);
    }
  }
  return first;
}

bool isWordChar(std::u16string_view text, ptrdiff_t index) {
  if (index < 0 || static_cast<size_t>(index) >= text.size()) return false;
  size_t at = static_cast<size_t>(index);
  const uint16_t code = static_cast<uint16_t>(text[at]);
  if (code >= 0xDC00u && code <= 0xDFFFu && at > 0) {
    const uint16_t prev = static_cast<uint16_t>(text[at - 1]);
    if (prev >= 0xD800u && prev <= 0xDBFFu) at -= 1;
  }
  return inWordRanges(codePointAtUnit(text, at));
}

int boundaryClass(std::u16string_view folded, size_t at, std::u16string_view term) {
  const bool opens_word = isWordChar(term, 0) && isWordChar(folded, static_cast<ptrdiff_t>(at) - 1);
  if (opens_word) return 0;
  const size_t last_start = term.size() - 1;
  const bool closes_word = isWordChar(term, static_cast<ptrdiff_t>(last_start)) &&
                           isWordChar(folded, static_cast<ptrdiff_t>(at + term.size()));
  return 1 + (closes_word ? 0 : 1);
}

size_t findNext(std::u16string_view hay, std::u16string_view needle, size_t from) {
  return hay.find(needle, from);
}

struct RunInfo {
  size_t run = 0;
  size_t terms = 0;
  size_t at = 0;
  size_t end = 0;
};

std::optional<size_t> phraseNext(std::u16string_view folded, size_t end, std::u16string_view next) {
  for (size_t gap = 0; gap <= kPhraseGap; ++gap) {
    if (gap > 0 && isWordChar(folded, static_cast<ptrdiff_t>(end + gap - 1))) return std::nullopt;
    if (end + gap <= folded.size() && folded.compare(end + gap, next.size(), next) == 0) return end + gap;
  }
  return std::nullopt;
}

RunInfo longestRun(std::u16string_view folded, const std::vector<SessionSearchQueryTerm>& terms,
                   const std::vector<std::vector<size_t>>& positions) {
  RunInfo best;
  for (size_t first = 0; first + 1 < terms.size(); ++first) {
    for (const size_t start : positions[first]) {
      size_t end = start + terms[first].folded.size();
      size_t count = 1;
      size_t units = terms[first].folded.size();
      for (size_t next = first + 1; next < terms.size(); ++next) {
        const auto at = phraseNext(folded, end, terms[next].folded);
        if (!at.has_value()) break;
        end = *at + terms[next].folded.size();
        ++count;
        units += terms[next].folded.size();
      }
      if (count >= 2 && units > best.run) best = {units, count, start, end};
      if (best.terms == terms.size()) return best;
    }
  }
  return best;
}

struct CoverInfo {
  size_t span = std::numeric_limits<size_t>::max();
  size_t at = 0;
};

CoverInfo shortestCover(const std::vector<std::vector<size_t>>& positions,
                        const std::vector<size_t>& lengths) {
  struct Entry {
    size_t at;
    size_t term;
  };
  std::vector<Entry> all;
  for (size_t term = 0; term < positions.size(); ++term) {
    for (const size_t at : positions[term]) all.push_back({at, term});
  }
  std::stable_sort(all.begin(), all.end(), [](const Entry& a, const Entry& b) { return a.at < b.at; });
  std::vector<size_t> in_window(positions.size(), 0);
  size_t covered = 0;
  size_t left = 0;
  CoverInfo best;
  for (const Entry& entry : all) {
    if (in_window[entry.term] == 0) ++covered;
    ++in_window[entry.term];
    while (covered == positions.size()) {
      const Entry& first = all[left];
      const size_t end = std::max(entry.at + lengths[entry.term], first.at + lengths[first.term]);
      if (end - first.at < best.span) best = {end - first.at, first.at};
      --in_window[first.term];
      if (in_window[first.term] == 0) --covered;
      ++left;
    }
  }
  return best;
}

std::vector<SessionSearchHighlightSpan> mergeSpans(std::vector<SessionSearchHighlightSpan> spans) {
  std::sort(spans.begin(), spans.end(), [](const auto& a, const auto& b) {
    return a.start < b.start || (a.start == b.start && a.end < b.end);
  });
  std::vector<SessionSearchHighlightSpan> merged;
  for (const auto& span : spans) {
    if (span.end <= span.start) continue;
    if (!merged.empty() && span.start <= merged.back().end) {
      merged.back().end = std::max(merged.back().end, span.end);
    } else {
      merged.push_back(span);
    }
  }
  return merged;
}

}  // namespace

bool sessionSearchCandidatesMatch(std::u16string_view folded, const SessionSearchCompiledQuery& query) {
  if (!query.trigram_candidates.empty()) {
    for (const auto& gram : query.trigram_candidates) {
      if (folded.find(gram) == std::u16string_view::npos) return false;
    }
    return true;
  }
  if (query.cjk_candidates) {
    const std::u16string grams = sessionSearchCjkGrams(folded);
    std::vector<std::u16string_view> tokens;
    size_t at = 0;
    while (at < grams.size()) {
      size_t end = at;
      while (end < grams.size() && grams[end] != u' ') ++end;
      if (end > at) tokens.emplace_back(grams.data() + at, end - at);
      at = end + 1;
    }
    for (const auto& term : query.terms) {
      const size_t cp_len = sessionSearchCodePointLength(term.folded);
      bool found = false;
      for (const auto token : tokens) {
        if (cp_len == 1) {
          if (token.size() >= term.folded.size() && token.compare(0, term.folded.size(), term.folded) == 0) { found = true; break; }
        } else if (token == term.folded) {
          found = true;
          break;
        }
      }
      if (!found) return false;
    }
  }
  return true;
}

std::optional<SessionSearchCompiledQuery> compileSessionSearchQuery(std::string_view query) {
  const std::u16string normalized = cleanSessionSearchText(query);
  SessionSearchCompiledQuery compiled;
  std::unordered_set<std::u16string> seen;
  size_t i = 0;
  auto pushTerm = [&](std::u16string_view captured) {
    std::u16string trimmed = trimSessionSearchText(captured);
    std::u16string folded = foldSessionSearchText(trimmed);
    if (folded.empty() || !seen.insert(folded).second) return;
    SessionSearchQueryTerm term;
    term.length = sessionSearchCodePointLength(folded);
    term.folded = std::move(folded);
    compiled.terms.push_back(std::move(term));
  };
  while (i < normalized.size()) {
    uint32_t cp = 0;
    const size_t units = codePointUnitsAt(normalized, i);
    cp = codePointAtUnit(normalized, i);
    if (cp == u'"') {
      const size_t start = i + 1;
      size_t end = start;
      while (end < normalized.size() && normalized[end] != u'"') ++end;
      pushTerm(std::u16string_view(normalized).substr(start, end - start));
      i = end < normalized.size() ? end + 1 : normalized.size();
    } else if (!sessionSearchIsWhitespace(cp)) {
      const size_t start = i;
      while (i < normalized.size()) {
        const uint32_t cur = codePointAtUnit(normalized, i);
        if (sessionSearchIsWhitespace(cur)) break;
        i += codePointUnitsAt(normalized, i);
      }
      pushTerm(std::u16string_view(normalized).substr(start, i - start));
    } else {
      i += units;
    }
  }
  if (compiled.terms.empty()) return std::nullopt;
  // 候选 Gram：至少 3 个折叠码点的词项参与三元组，否则全 CJK 小词项走二元候选。
  std::vector<std::vector<std::u16string>> per_term;
  for (const auto& term : compiled.terms) {
    if (term.length < kTrigramLength) continue;
    std::vector<uint32_t> points;
    for (size_t at = 0; at < term.folded.size();) {
      const uint32_t cp = codePointAtUnit(term.folded, at);
      points.push_back(cp);
      at += codePointUnitsAt(term.folded, at);
    }
    std::vector<std::u16string> grams;
    std::unordered_set<std::u16string> unique;
    for (size_t at = 0; at + kTrigramLength <= points.size(); ++at) {
      std::u16string gram;
      for (size_t k = 0; k < kTrigramLength; ++k) {
        const uint32_t cp = points[at + k];
        if (cp <= 0xFFFFu) gram.push_back(static_cast<char16_t>(cp));
        else {
          const uint32_t v = cp - 0x10000u;
          gram.push_back(static_cast<char16_t>(0xD800u + (v >> 10)));
          gram.push_back(static_cast<char16_t>(0xDC00u + (v & 0x3FFu)));
        }
      }
      if (unique.insert(gram).second) grams.push_back(std::move(gram));
    }
    per_term.push_back(std::move(grams));
  }
  if (!per_term.empty()) {
    const size_t share = std::max<size_t>(1, kMaxTrigrams / per_term.size());
    std::unordered_set<std::u16string> chosen;
    for (const auto& grams : per_term) {
      const size_t stride = std::max<size_t>(1, (grams.size() + share - 1) / share);
      for (size_t at = 0; at < grams.size(); at += stride) {
        if (chosen.insert(grams[at]).second) compiled.trigram_candidates.push_back(grams[at]);
      }
      if (!grams.empty() && chosen.insert(grams.back()).second) compiled.trigram_candidates.push_back(grams.back());
    }
  } else {
    const bool all_cjk = std::all_of(compiled.terms.begin(), compiled.terms.end(),
                                     [](const auto& t) { return sessionSearchIsCjk(t.folded); });
    if (all_cjk && std::all_of(compiled.terms.begin(), compiled.terms.end(),
                              [](const auto& t) { return sessionSearchCodePointLength(t.folded) <= 2; })) {
      compiled.cjk_candidates = true;
    }
  }
  return compiled;
}

std::optional<SessionSearchAnalysis> analyzeSessionSearchText(std::u16string_view folded,
                                                              const std::vector<SessionSearchQueryTerm>& terms) {
  if (terms.empty()) return std::nullopt;
  uint64_t hits = 0;
  std::vector<int> words;
  std::vector<std::vector<size_t>> positions;
  for (const auto& term : terms) {
    size_t at = findNext(folded, term.folded, 0);
    if (at == std::u16string_view::npos) return std::nullopt;
    int best = 0;
    std::vector<size_t> found;
    while (at != std::u16string_view::npos) {
      ++hits;
      if (best < 2) best = std::max(best, boundaryClass(folded, at, term.folded));
      if (found.size() < kTrackedOccurrences) found.push_back(at);
      at = findNext(folded, term.folded, at + term.folded.size());
    }
    words.push_back(best);
    positions.push_back(std::move(found));
  }
  std::vector<size_t> lengths;
  size_t query_units = 0;
  for (const auto& term : terms) {
    lengths.push_back(term.folded.size());
    query_units += term.folded.size();
  }
  const RunInfo longest = longestRun(folded, terms, positions);
  CoverInfo cover;
  if (terms.size() == 1) cover = {query_units, positions[0][0]};
  else if (longest.terms == terms.size()) cover = {longest.end - longest.at, longest.at};
  else cover = shortestCover(positions, lengths);
  std::u16string whole;
  for (size_t i = 0; i < terms.size(); ++i) {
    if (i > 0) whole.push_back(u' ');
    whole += terms[i].folded;
  }
  size_t max_term = 0;
  for (const size_t length : lengths) max_term = std::max(max_term, length);
  SessionSearchAnalysis out;
  out.match.hits = hits;
  out.match.whole = folded == whole;
  out.match.words = std::move(words);
  out.match.run = std::max(longest.run, max_term);
  out.match.span = cover.span;
  out.match.query = query_units;
  out.match.length = folded.size();
  out.focus = longest.terms >= 2 ? longest.at : cover.at;
  return out;
}

std::optional<SessionSearchTextMatch> matchSessionSearchText(std::u16string_view text,
                                                             const std::vector<SessionSearchQueryTerm>& terms) {
  const std::u16string folded = foldSessionSearchText(text);
  auto analysis = analyzeSessionSearchText(folded, terms);
  if (!analysis.has_value()) return std::nullopt;
  return std::move(analysis->match);
}

double sessionSearchMatchScore(const SessionSearchTextMatch& match) {
  const double occurrences = 1.0 + std::log(static_cast<double>(match.hits));
  double word_sum = 0.0;
  for (const int word : match.words) word_sum += static_cast<double>(word);
  const double words = match.words.empty() ? 0.0 : word_sum / static_cast<double>(match.words.size());
  const double phrase = static_cast<double>(match.run) / static_cast<double>(match.query);
  const double near = std::min(1.0, static_cast<double>(match.query) / static_cast<double>(match.span));
  const double cohesion = 1.0 + 2.0 * phrase * phrase + 0.5 * near;
  const double exactness = (match.whole ? 2.0 : 1.0) * (1.0 + 1.5 * words);
  return occurrences * exactness * cohesion /
         (1.0 + std::log1p(static_cast<double>(match.length) / 1000.0) * (1.0 - 0.5 * phrase));
}

SessionSearchExcerpt buildSessionSearchExcerpt(std::u16string_view text,
                                               const std::vector<SessionSearchQueryTerm>& terms,
                                               size_t max_chars) {
  SessionSearchExcerpt out;
  if (text.empty()) return out;
  const SessionSearchFoldedText folded = foldSessionSearchTextWithOffsets(text);
  std::vector<SessionSearchHighlightSpan> spans;
  for (const auto& term : terms) {
    size_t at = folded.folded.find(term.folded, 0);
    while (at != std::u16string::npos) {
      const size_t end_index = at + term.folded.size() - 1;
      if (end_index < folded.ends.size()) spans.push_back({folded.starts[at], folded.ends[end_index]});
      at = folded.folded.find(term.folded, at + term.folded.size());
    }
  }
  const auto all = mergeSpans(std::move(spans));
  std::vector<size_t> offsets{0};
  for (size_t at = 0; at < text.size();) {
    const size_t units = codePointUnitsAt(text, at);
    at += units;
    offsets.push_back(at);
  }
  const size_t total = offsets.size() - 1;
  if (total <= max_chars) {
    out.snippet = std::u16string(text);
    out.highlights = all;
    return out;
  }
  auto analysis = analyzeSessionSearchText(folded.folded, terms);
  const size_t focus_unit = analysis.has_value() ? folded.starts[analysis->focus] : (all.empty() ? 0 : all[0].start);
  size_t match_point = 0;
  while (match_point + 1 < total && offsets[match_point + 1] <= focus_unit) ++match_point;
  auto fits = [&](size_t start, size_t end) {
    return end - start + (start > 0 ? 1 : 0) + (end < total ? 1 : 0) <= max_chars;
  };
  size_t start_point = match_point > max_chars / 4 ? match_point - max_chars / 4 : 0;
  size_t end_point = std::min(total, start_point + max_chars);
  while (!fits(start_point, end_point) && end_point > start_point) --end_point;
  if (end_point == total) {
    start_point = total > max_chars ? total - max_chars : 0;
    while (!fits(start_point, total) && start_point < total) ++start_point;
  }
  const std::u16string prefix = start_point > 0 ? std::u16string(1, u'…') : std::u16string();
  const std::u16string suffix = end_point < total ? std::u16string(1, u'…') : std::u16string();
  const size_t from = offsets[start_point];
  const size_t to = offsets[end_point];
  out.snippet = prefix + std::u16string(text.substr(from, to - from)) + suffix;
  const ptrdiff_t shift = static_cast<ptrdiff_t>(prefix.size()) - static_cast<ptrdiff_t>(from);
  std::vector<SessionSearchHighlightSpan> visible;
  for (const auto& span : all) {
    if (span.end <= from || span.start >= to) continue;
    const std::ptrdiff_t start = static_cast<ptrdiff_t>(std::max(from, span.start)) + shift;
    const std::ptrdiff_t end = static_cast<ptrdiff_t>(std::min(to, span.end)) + shift;
    if (start >= 0 && end > start) visible.push_back({static_cast<size_t>(start), static_cast<size_t>(end)});
  }
  out.highlights = mergeSpans(std::move(visible));
  return out;
}

}  // namespace dsh::compat
