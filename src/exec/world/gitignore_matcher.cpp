#include "exec/world/gitignore_matcher.h"

#include "compat/paths.h"

#include <algorithm>
#include <cctype>
#include <fstream>

namespace dsh::exec {

namespace {

constexpr size_t kMaxBraceExpansions = 256;
constexpr size_t kMaxGlobSteps = 4096;
constexpr int kMaxGlobDepth = 64;

// 展开单层或多层 {a,b,c} 花括号模式列表（上限 256 项防止组合爆炸）
void expandBracesRecursive(std::string_view pat, std::vector<std::string>& out) {
  if (out.size() >= kMaxBraceExpansions) return;
  size_t open_pos = std::string_view::npos;
  size_t close_pos = std::string_view::npos;
  int depth = 0;
  for (size_t i = 0; i < pat.size(); ++i) {
    if (pat[i] == '{') {
      if (depth == 0) open_pos = i;
      ++depth;
    } else if (pat[i] == '}') {
      if (depth > 0) {
        --depth;
        if (depth == 0) {
          close_pos = i;
          break;
        }
      }
    }
  }

  if (open_pos == std::string_view::npos || close_pos == std::string_view::npos) {
    if (out.size() < kMaxBraceExpansions) out.emplace_back(pat);
    return;
  }

  const std::string_view prefix = pat.substr(0, open_pos);
  const std::string_view body = pat.substr(open_pos + 1, close_pos - open_pos - 1);
  const std::string_view suffix = pat.substr(close_pos + 1);

  size_t start = 0;
  int inner_depth = 0;
  bool has_comma = false;
  for (size_t i = 0; i <= body.size() && out.size() < kMaxBraceExpansions; ++i) {
    if (i < body.size()) {
      if (body[i] == '{') ++inner_depth;
      else if (body[i] == '}' && inner_depth > 0) --inner_depth;
    }
    if ((i == body.size() || (body[i] == ',' && inner_depth == 0))) {
      if (i < body.size()) has_comma = true;
      if (has_comma || i < body.size()) {
        std::string combined;
        combined.reserve(prefix.size() + (i - start) + suffix.size());
        combined.append(prefix);
        combined.append(body.substr(start, i - start));
        combined.append(suffix);
        expandBracesRecursive(combined, out);
      }
      start = i + 1;
    }
  }
  if (!has_comma && out.size() < kMaxBraceExpansions) {
    out.emplace_back(pat);
  }
}

bool matchCharClass(std::string_view pat, size_t& p_idx, char ch) {
  // pat[p_idx] == '['
  size_t i = p_idx + 1;
  bool invert = false;
  if (i < pat.size() && (pat[i] == '!' || pat[i] == '^')) {
    invert = true;
    ++i;
  }
  bool matched = false;
  while (i < pat.size() && pat[i] != ']') {
    if (i + 2 < pat.size() && pat[i + 1] == '-' && pat[i + 2] != ']') {
      if (static_cast<unsigned char>(ch) >= static_cast<unsigned char>(pat[i]) &&
          static_cast<unsigned char>(ch) <= static_cast<unsigned char>(pat[i + 2])) {
        matched = true;
      }
      i += 3;
    } else {
      if (pat[i] == ch) matched = true;
      ++i;
    }
  }
  if (i >= pat.size() || pat[i] != ']') return false;
  p_idx = i + 1;
  return invert ? !matched : matched;
}

bool matchGlobCore(std::string_view pat, size_t p, std::string_view txt, size_t t,
                   size_t& steps, int depth) {
  if (depth > kMaxGlobDepth || ++steps > kMaxGlobSteps) return false;
  while (p < pat.size()) {
    if (pat[p] == '*') {
      // git 只为“完整路径段”的 ** 赋予跨目录含义；其余连续 * 等同单个 *
      const bool segment_start = (p == 0 || pat[p - 1] == '/');
      if (segment_start && p + 1 < pat.size() && pat[p + 1] == '*') {
        if (p + 2 == pat.size()) return true;
        if (pat[p + 2] == '/') {
          // "**/": 匹配 0 个或多个完整目录层级
          const size_t after = p + 3;
          if (matchGlobCore(pat, after, txt, t, steps, depth + 1)) return true;
          for (size_t k = t; k < txt.size(); ++k) {
            if (steps > kMaxGlobSteps) return false;
            if (txt[k] == '/' && matchGlobCore(pat, after, txt, k + 1, steps, depth + 1)) return true;
          }
          return false;
        }
        // 段首但不是 "**/"（如 **foo）：退回普通单 * 语义
      }
      // 单 '*': 仅匹配非 '/' 字符（连续 * 合并）
      ++p;
      while (p < pat.size() && pat[p] == '*') ++p;
      for (size_t k = t; k <= txt.size(); ++k) {
        if (steps > kMaxGlobSteps) return false;
        if (matchGlobCore(pat, p, txt, k, steps, depth + 1)) return true;
        if (k == txt.size() || txt[k] == '/') break;
      }
      return false;
    }

    if (t >= txt.size()) return false;

    if (pat[p] == '?') {
      if (txt[t] == '/') return false;
      ++p;
      ++t;
    } else if (pat[p] == '[') {
      if (txt[t] == '/') return false;
      size_t next_p = p;
      if (!matchCharClass(pat, next_p, txt[t])) {
        if (next_p == p) {
          if (txt[t] != '[') return false;
          ++p;
          ++t;
        } else {
          return false;
        }
      } else {
        p = next_p;
        ++t;
      }
    } else {
#if defined(_WIN32)
      if (std::tolower(static_cast<unsigned char>(pat[p])) !=
          std::tolower(static_cast<unsigned char>(txt[t]))) {
        return false;
      }
#else
      if (pat[p] != txt[t]) return false;
#endif
      ++p;
      ++t;
    }
  }
  return t == txt.size();
}

bool matchGlobBounded(std::string_view pat, std::string_view txt) {
  size_t steps = 0;
  return matchGlobCore(pat, 0, txt, 0, steps, 0);
}

std::string_view basenameOf(std::string_view path_slash) {
  const size_t slash = path_slash.rfind('/');
  return slash == std::string_view::npos ? path_slash : path_slash.substr(slash + 1);
}

}  // namespace

bool matchExtendedGlob(std::string_view pattern, std::string_view rel_path) {
  std::string norm_pat(pattern);
  for (char& c : norm_pat) {
    if (c == '\\') c = '/';
  }
  while (norm_pat.starts_with("./")) norm_pat.erase(0, 2);

  std::string norm_path(rel_path);
  for (char& c : norm_path) {
    if (c == '\\') c = '/';
  }
  while (norm_path.starts_with("./")) norm_path.erase(0, 2);

  std::vector<std::string> expanded;
  expandBracesRecursive(norm_pat, expanded);
  const std::string_view base = basenameOf(norm_path);

  for (const auto& sub_pat : expanded) {
    if (matchGlobBounded(sub_pat, norm_path)) return true;
    // 若模式不含 '/'（如 "*.cpp"），对齐常见直觉允许在任意子目录文件名上命中
    if (sub_pat.find('/') == std::string::npos && matchGlobBounded(sub_pat, base)) {
      return true;
    }
  }
  return false;
}

GitIgnoreFilter::GitIgnoreFilter(const std::filesystem::path& workspace_root)
    : root_(workspace_root) {
  enterDirectory(root_, "");
}

void GitIgnoreFilter::enterDirectory(const std::filesystem::path& dir_path,
                                     std::string_view dir_rel_slash) {
  const auto gi_path = compat::toNativeLongPath(dir_path / ".gitignore");
  std::error_code ec;
  if (!std::filesystem::is_regular_file(gi_path, ec)) return;

  std::ifstream in(gi_path, std::ios::binary);
  if (!in.is_open()) return;

  std::string prefix(dir_rel_slash);
  while (!prefix.empty() && prefix.back() == '/') prefix.pop_back();

  std::string line;
  while (std::getline(in, line)) {
    if (!line.empty() && line.back() == '\r') line.pop_back();
    // 忽略纯空白与注释行
    size_t first_non_ws = line.find_first_not_of(" \t");
    if (first_non_ws == std::string::npos) continue;
    if (line[first_non_ws] == '#') continue;
    while (!line.empty() && (line.back() == ' ' || line.back() == '\t')) line.pop_back();
    if (line.empty()) continue;

    Rule r;
    r.base_prefix = prefix;
    std::string_view sv(line);
    if (sv.front() == '!') {
      r.negated = true;
      sv.remove_prefix(1);
    }
    if (sv.empty()) continue;
    if (sv.back() == '/') {
      r.dir_only = true;
      sv.remove_suffix(1);
    }
    if (sv.empty()) continue;
    if (sv.front() == '/') {
      r.anchored = true;
      sv.remove_prefix(1);
    } else if (sv.find('/') != std::string_view::npos) {
      // 规范：模式内部（非末尾）包含 '/' 时视为相对当前 .gitignore 所在目录锚定
      r.anchored = true;
    }
    r.pattern.assign(sv);
    if (!r.pattern.empty()) {
      rules_.push_back(std::move(r));
    }
  }
}

bool GitIgnoreFilter::isIgnored(std::string_view rel_path_slash, bool is_dir) const {
  const std::string_view base = basenameOf(rel_path_slash);
  if (base == ".git") return true;

  bool ignored = false;
  for (const auto& r : rules_) {
    if (r.dir_only && !is_dir) continue;

    std::string_view scoped = rel_path_slash;
    if (!r.base_prefix.empty()) {
      if (scoped.size() <= r.base_prefix.size() ||
          !scoped.starts_with(r.base_prefix) ||
          scoped[r.base_prefix.size()] != '/') {
        continue;
      }
      scoped.remove_prefix(r.base_prefix.size() + 1);
    }

    bool hit = false;
    if (r.anchored) {
      hit = matchGlobBounded(r.pattern, scoped);
    } else {
      hit = matchGlobBounded(r.pattern, basenameOf(scoped)) ||
            matchGlobBounded("**/" + r.pattern, scoped);
    }
    if (hit) {
      ignored = !r.negated;
    }
  }
  if (!ignored && !is_dir) {
    // 祖先目录被忽略时，其内文件同样被忽略（git：被忽略目录内的文件不能靠 ! 规则复活）
    for (size_t pos = rel_path_slash.find('/'); pos != std::string_view::npos;
         pos = rel_path_slash.find('/', pos + 1)) {
      if (isIgnored(rel_path_slash.substr(0, pos), true)) return true;
    }
  }
  return ignored;
}

}  // namespace dsh::exec
