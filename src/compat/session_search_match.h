#pragma once

#include "compat/session_search_text.h"

#include <cstdint>
#include <optional>
#include <string_view>
#include <vector>

namespace dsh::compat {

struct SessionSearchQueryTerm {
  std::u16string folded;
  size_t length = 0;  // 折叠词项的 Unicode 码点数（用于候选判定）
};

struct SessionSearchCompiledQuery {
  std::vector<SessionSearchQueryTerm> terms;
  std::vector<std::u16string> trigram_candidates;
  bool cjk_candidates = false;
};

struct SessionSearchTextMatch {
  uint64_t hits = 0;
  bool whole = false;
  std::vector<int> words;
  size_t run = 0;
  size_t span = 0;
  size_t query = 0;
  size_t length = 0;
};

struct SessionSearchAnalysis {
  SessionSearchTextMatch match;
  size_t focus = 0;
};

struct SessionSearchExcerpt {
  std::u16string snippet;
  std::vector<SessionSearchHighlightSpan> highlights;
};

std::optional<SessionSearchCompiledQuery> compileSessionSearchQuery(std::string_view query);
// 在已折叠文本上做精确校验与相关性事实统计（对应上游 analyze/focus）。
std::optional<SessionSearchAnalysis> analyzeSessionSearchText(std::u16string_view folded,
                                                              const std::vector<SessionSearchQueryTerm>& terms);
std::optional<SessionSearchTextMatch> matchSessionSearchText(std::u16string_view text,
                                                             const std::vector<SessionSearchQueryTerm>& terms);
double sessionSearchMatchScore(const SessionSearchTextMatch& match);
SessionSearchExcerpt buildSessionSearchExcerpt(std::u16string_view text,
                                               const std::vector<SessionSearchQueryTerm>& terms,
                                               size_t max_chars);
bool sessionSearchCandidatesMatch(std::u16string_view folded, const SessionSearchCompiledQuery& query);

}  // namespace dsh::compat
