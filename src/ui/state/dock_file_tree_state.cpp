// 右侧工作台文件树自然排序、排除规则匹配与过滤行构建
#include "ui/state/dock_workbench_state.h"

#include <algorithm>
#include <cwctype>
#include <map>

namespace dsh::ui {

namespace {

// 大小写不敏感的自然数字排序（如 file2 排在 file10 之前）
struct NaturalLessW {
  bool operator()(std::wstring_view a, std::wstring_view b) const noexcept {
    size_t i = 0;
    size_t j = 0;
    while (i < a.size() && j < b.size()) {
      const bool da = (a[i] >= L'0' && a[i] <= L'9');
      const bool db = (b[j] >= L'0' && b[j] <= L'9');
      if (da && db) {
        const size_t i0 = i;
        const size_t j0 = j;
        while (i < a.size() && a[i] == L'0') ++i;
        while (j < b.size() && b[j] == L'0') ++j;
        size_t i1 = i;
        size_t j1 = j;
        while (i1 < a.size() && a[i1] >= L'0' && a[i1] <= L'9') ++i1;
        while (j1 < b.size() && b[j1] >= L'0' && b[j1] <= L'9') ++j1;
        const size_t len_a = i1 - i;
        const size_t len_b = j1 - j;
        if (len_a != len_b) return len_a < len_b;
        for (size_t k = 0; k < len_a; ++k) {
          if (a[i + k] != b[j + k]) return a[i + k] < b[j + k];
        }
        if ((i - i0) != (j - j0)) return (i - i0) < (j - j0);
        i = i1;
        j = j1;
        continue;
      }
      const wchar_t ca = static_cast<wchar_t>(std::towlower(a[i]));
      const wchar_t cb = static_cast<wchar_t>(std::towlower(b[j]));
      if (ca != cb) return ca < cb;
      ++i;
      ++j;
    }
    if (a.size() != b.size()) return a.size() < b.size();
    return a < b;
  }
};

bool isHiddenSegment(std::wstring_view path) {
  size_t start = 0;
  while (start < path.size()) {
    const size_t slash = path.find(L'/', start);
    const size_t end = (slash == std::wstring_view::npos) ? path.size() : slash;
    if (end > start && path[start] == L'.') return true;
    if (slash == std::wstring_view::npos) break;
    start = slash + 1;
  }
  return false;
}

bool containsCiW(std::wstring_view hay, std::wstring_view ndl) {
  if (ndl.empty()) return true;
  auto it = std::search(hay.begin(), hay.end(), ndl.begin(), ndl.end(),
                        [](wchar_t a, wchar_t b) { return std::towlower(a) == std::towlower(b); });
  return it != hay.end();
}

// 简单大小写不敏感通配符匹配（支持 * 与 ?）
bool wildcardMatchCi(std::wstring_view pat, std::wstring_view str) {
  size_t pi = 0;
  size_t si = 0;
  size_t star_p = std::wstring_view::npos;
  size_t star_s = 0;
  while (si < str.size()) {
    if (pi < pat.size() && (pat[pi] == L'?' || std::towlower(pat[pi]) == std::towlower(str[si]))) {
      ++pi;
      ++si;
    } else if (pi < pat.size() && pat[pi] == L'*') {
      star_p = pi++;
      star_s = si;
    } else if (star_p != std::wstring_view::npos) {
      pi = star_p + 1;
      si = ++star_s;
    } else {
      return false;
    }
  }
  while (pi < pat.size() && pat[pi] == L'*') ++pi;
  return pi == pat.size();
}

bool matchRuleAgainstPath(std::wstring_view raw_pattern, std::wstring_view norm_path) {
  size_t b = 0;
  size_t e = raw_pattern.size();
  while (b < e && std::iswspace(raw_pattern[b])) ++b;
  while (e > b && std::iswspace(raw_pattern[e - 1])) --e;
  if (b >= e) return false;

  std::wstring pat(raw_pattern.substr(b, e - b));
  for (wchar_t& c : pat) {
    if (c == L'\\') c = L'/';
  }
  while (pat.starts_with(L"./")) pat.erase(0, 2);
  while (pat.size() > 1 && pat.back() == L'/') pat.pop_back();
  if (pat.empty()) return false;

  const bool has_glob = (pat.find(L'*') != std::wstring::npos || pat.find(L'?') != std::wstring::npos);
  const bool has_slash = (pat.find(L'/') != std::wstring::npos);

  if (has_slash) {
    if (has_glob) {
      return wildcardMatchCi(pat, norm_path);
    }
    if (norm_path.size() >= pat.size()) {
      const bool prefix_match = std::equal(pat.begin(), pat.end(), norm_path.begin(),
                                           [](wchar_t a, wchar_t b) { return std::towlower(a) == std::towlower(b); });
      if (prefix_match && (norm_path.size() == pat.size() || norm_path[pat.size()] == L'/')) {
        return true;
      }
    }
    return false;
  }

  // 逐段匹配目录或文件名（如 node_modules、*.log、build）
  size_t start = 0;
  while (start < norm_path.size()) {
    const size_t slash = norm_path.find(L'/', start);
    const std::wstring_view seg =
        (slash == std::wstring_view::npos) ? norm_path.substr(start) : norm_path.substr(start, slash - start);
    if (has_glob) {
      if (wildcardMatchCi(pat, seg)) return true;
    } else if (seg.size() == pat.size() &&
               std::equal(pat.begin(), pat.end(), seg.begin(),
                          [](wchar_t a, wchar_t b) { return std::towlower(a) == std::towlower(b); })) {
      return true;
    }
    if (slash == std::wstring_view::npos) break;
    start = slash + 1;
  }
  return false;
}

}  // namespace

bool DockWorkbenchState::matchesExclusionRules(std::wstring_view rel_path) const {
  if (respect_gitignore_) {
    static constexpr std::wstring_view kDefaultIgnored[] = {
        L".git", L"node_modules", L"__pycache__", L".DS_Store",
    };
    for (std::wstring_view pat : kDefaultIgnored) {
      if (matchRuleAgainstPath(pat, rel_path)) return true;
    }
  }
  for (const auto& rule : exclusion_rules_) {
    if (rule.enabled && matchRuleAgainstPath(rule.pattern, rel_path)) {
      return true;
    }
  }
  return false;
}

std::vector<FileTreeRow> DockWorkbenchState::buildVisibleFileTreeRows(std::wstring_view query,
                                                                      size_t* out_match_count,
                                                                      bool* out_hidden_left_out,
                                                                      bool* out_excluded_left_out) const {
  std::vector<FileTreeRow> rows;
  if (out_match_count) *out_match_count = 0;
  if (out_hidden_left_out) *out_hidden_left_out = false;
  if (out_excluded_left_out) *out_excluded_left_out = false;

  if (!query.empty()) {
    for (const auto& raw_f : workspace_files_w_) {
      std::wstring norm = raw_f;
      for (wchar_t& c : norm) {
        if (c == L'\\') c = L'/';
      }
      if (!containsCiW(norm, query)) continue;
      if (!show_hidden_files_ && isHiddenSegment(norm)) {
        if (out_hidden_left_out) *out_hidden_left_out = true;
        continue;
      }
      if (matchesExclusionRules(norm)) {
        if (out_excluded_left_out) *out_excluded_left_out = true;
        continue;
      }
      rows.push_back({norm, norm, 0, false, false});
    }
    std::sort(rows.begin(), rows.end(),
              [](const FileTreeRow& a, const FileTreeRow& b) { return NaturalLessW{}(a.rel_path, b.rel_path); });
    if (out_match_count) *out_match_count = rows.size();
    return rows;
  }

  struct TreeNode {
    std::wstring rel_path;
    std::wstring name;
    bool is_dir = false;
    std::map<std::wstring, TreeNode, NaturalLessW> children;
  };
  TreeNode root;
  root.is_dir = true;

  for (const auto& raw_path : workspace_files_w_) {
    std::wstring norm = raw_path;
    for (wchar_t& c : norm) {
      if (c == L'\\') c = L'/';
    }
    if (!show_hidden_files_ && isHiddenSegment(norm)) {
      if (out_hidden_left_out) *out_hidden_left_out = true;
      continue;
    }
    if (matchesExclusionRules(norm)) {
      if (out_excluded_left_out) *out_excluded_left_out = true;
      continue;
    }
    TreeNode* cur = &root;
    std::wstring acc;
    size_t start = 0;
    while (start < norm.size()) {
      const size_t slash = norm.find(L'/', start);
      const bool has_more = (slash != std::wstring_view::npos);
      std::wstring part = has_more ? norm.substr(start, slash - start) : norm.substr(start);
      start = has_more ? (slash + 1) : norm.size();
      if (part.empty()) continue;
      if (!acc.empty()) acc.push_back(L'/');
      acc += part;
      auto& child = cur->children[part];
      if (child.name.empty()) {
        child.name = part;
        child.rel_path = acc;
        child.is_dir = has_more;
      } else if (has_more) {
        child.is_dir = true;
      }
      cur = &child;
    }
  }

  std::function<void(const TreeNode&, int)> emitNode = [&](const TreeNode& node, int depth) {
    for (const auto& [_, ch] : node.children) {
      if (!ch.is_dir) continue;
      const bool exp = expanded_dirs_.contains(ch.rel_path) ? expanded_dirs_.at(ch.rel_path) : false;
      rows.push_back({ch.rel_path, ch.name, depth, true, exp});
      if (exp) emitNode(ch, depth + 1);
    }
    for (const auto& [_, ch] : node.children) {
      if (ch.is_dir) continue;
      rows.push_back({ch.rel_path, ch.name, depth, false, false});
    }
  };
  emitNode(root, 0);
  if (out_match_count) *out_match_count = rows.size();
  return rows;
}

}  // namespace dsh::ui
