#include "plugin/builtins/plugin_market_fetcher.h"

#include "base/crypto.h"
#include "base/utf.h"
#include "compat/paths.h"
#include "exec/world/local_world.h"
#include "llm/types.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <fstream>
#include <sstream>

namespace dsh::plugin::market {

std::string trimAscii(std::string_view sv) {
  size_t b = 0;
  size_t e = sv.size();
  while (b < e && std::isspace(static_cast<unsigned char>(sv[b]))) ++b;
  while (e > b && std::isspace(static_cast<unsigned char>(sv[e - 1]))) --e;
  return std::string(sv.substr(b, e - b));
}

std::string lowerAscii(std::string_view sv) {
  std::string out(sv);
  std::transform(out.begin(), out.end(), out.begin(),
                 [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
  return out;
}

std::pair<std::string, std::string> parseLocalizedText(const nlohmann::json& val,
                                                       std::string_view fallback) {
  if (val.is_string()) {
    const std::string s = val.get<std::string>();
    return {s, s};
  }
  if (val.is_object()) {
    std::string en = llm::jsonStrOr(val, "en");
    std::string zh = llm::jsonStrOr(val, "zh");
    if (zh.empty()) zh = en;
    if (en.empty()) en = zh;
    if (!zh.empty() || !en.empty()) return {std::move(zh), std::move(en)};
  }
  const std::string fb(fallback);
  return {fb, fb};
}

std::string sanitizeBundleId(std::string_view raw) {
  std::string out;
  out.reserve(raw.size());
  for (unsigned char c : raw) {
    if (c == '@') continue;
    if (c == '/') {
      if (!out.empty() && out.back() != '.') out.push_back('.');
    } else if (std::isalnum(c) || c == '-' || c == '_' || c == '.') {
      out.push_back(static_cast<char>(c));
    }
  }
  while (!out.empty() && !std::isalnum(static_cast<unsigned char>(out.front()))) {
    out.erase(out.begin());
  }
  while (!out.empty() && out.back() == '.') out.pop_back();
  return out;
}

std::string shellSingleQuoteLocal(std::string_view s) {
  std::string out = "'";
  out.reserve(s.size() + 4);
  for (char c : s) {
    if (c == '\'') {
#if defined(_WIN32)
      out += "''";
#else
      out += "'\\''";
#endif
    } else {
      out.push_back(c);
    }
  }
  out.push_back('\'');
  return out;
}

bool isSafeGitUrlToken(std::string_view sv) noexcept {
  if (sv.empty() || sv.front() == '-') return false;
  for (unsigned char c : sv) {
    const bool ok = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
                    c == '.' || c == '_' || c == '~' || c == ':' || c == '@' || c == '/' || c == '-';
    if (!ok) return false;
  }
  return true;
}

bool isSafeRelativeIndexPath(std::string_view p) {
  if (p.empty() || p.front() == '/' || p.back() == '/' || p.find('\\') != std::string_view::npos ||
      p.find(':') != std::string_view::npos || !isSafeGitUrlToken(p)) {
    return false;
  }
  size_t s = 0;
  while (s <= p.size()) {
    const size_t sl = p.find('/', s);
    const std::string_view seg = (sl == std::string_view::npos) ? p.substr(s) : p.substr(s, sl - s);
    if (seg.empty() || seg == "." || seg == ".." || seg.front() == '-') return false;
    if (sl == std::string_view::npos) break;
    s = sl + 1;
  }
  return true;
}

bool isSafeGitRefToken(std::string_view r) {
  if (r.empty() || r.front() == '-' || r.find("..") != std::string_view::npos ||
      r.find("@{") != std::string_view::npos) {
    return false;
  }
  for (unsigned char c : r) {
    if (c <= 0x20 || c == 0x7F || c == '\\' || c == '"' || c == '\'' || c == '`' || c == '$' ||
        c == ';' || c == '&' || c == '|' || c == '<' || c == '>' || c == '*' || c == '?' || c == '[') {
      return false;
    }
  }
  return true;
}

std::string urlDecodeSimple(std::string_view in) {
  std::string out;
  out.reserve(in.size());
  for (size_t i = 0; i < in.size(); ++i) {
    if (in[i] == '%' && i + 2 < in.size() &&
        std::isxdigit(static_cast<unsigned char>(in[i + 1])) &&
        std::isxdigit(static_cast<unsigned char>(in[i + 2]))) {
      const auto hexVal = [](char ch) -> int {
        if (ch >= '0' && ch <= '9') return ch - '0';
        if (ch >= 'a' && ch <= 'f') return ch - 'a' + 10;
        return ch - 'A' + 10;
      };
      out.push_back(static_cast<char>((hexVal(in[i + 1]) << 4) | hexVal(in[i + 2])));
      i += 2;
    } else {
      out.push_back(in[i]);
    }
  }
  return out;
}

std::optional<ParsedGitIndexSource> tryParseGitIndexUrl(std::string_view raw_url) {
  std::string u = trimAscii(raw_url);
  bool explicit_git = false;
  if (u.starts_with("git+https://") || u.starts_with("git+http://") || u.starts_with("git+ssh://")) {
    explicit_git = true;
    u.erase(0, 4);
  }
  if (!u.starts_with("https://") && !u.starts_with("http://") && !u.starts_with("ssh://")) {
    return std::nullopt;
  }

  std::string query_part;
  std::string frag_part;
  const size_t qpos = u.find('?');
  const size_t fpos = u.find('#');
  std::string base_url = u;
  if (qpos != std::string::npos && fpos != std::string::npos) {
    if (qpos < fpos) {
      base_url = u.substr(0, qpos);
      query_part = u.substr(qpos + 1, fpos - qpos - 1);
      frag_part = u.substr(fpos + 1);
    } else {
      base_url = u.substr(0, fpos);
      frag_part = u.substr(fpos + 1, qpos - fpos - 1);
      query_part = u.substr(qpos + 1);
    }
  } else if (qpos != std::string::npos) {
    base_url = u.substr(0, qpos);
    query_part = u.substr(qpos + 1);
  } else if (fpos != std::string::npos) {
    base_url = u.substr(0, fpos);
    frag_part = u.substr(fpos + 1);
  }

  const size_t scheme_end = base_url.find("://");
  if (scheme_end == std::string::npos) return std::nullopt;
  const std::string scheme = lowerAscii(std::string_view(base_url).substr(0, scheme_end));
  const std::string_view rest = std::string_view(base_url).substr(scheme_end + 3);
  const size_t slash = rest.find('/');
  if (slash == std::string_view::npos) return std::nullopt;

  const std::string_view authority = rest.substr(0, slash);
  if (!isSafeGitUrlToken(authority)) return std::nullopt;
  std::string host;
  if (scheme == "ssh") {
    const size_t at = authority.rfind('@');
    if (at == 0) return std::nullopt;
    host = lowerAscii(at == std::string_view::npos ? authority : authority.substr(at + 1));
  } else {
    if (authority.find('@') != std::string_view::npos) return std::nullopt;
    host = lowerAscii(authority);
  }
  if (!isSafeGitUrlToken(host)) return std::nullopt;
  std::string repo_path(rest.substr(slash + 1));
  while (!repo_path.empty() && repo_path.back() == '/') repo_path.pop_back();

  if (!explicit_git) {
    const bool ends_git = repo_path.size() > 4 && repo_path.ends_with(".git");
    const size_t s1 = repo_path.find('/');
    const bool two_seg_gh = (host == "github.com" && s1 != std::string::npos &&
                             repo_path.find('/', s1 + 1) == std::string_view::npos &&
                             !repo_path.ends_with(".json"));
    if (!ends_git && !two_seg_gh) return std::nullopt;
  }

  std::string slug = repo_path;
  if (slug.size() > 4 && slug.ends_with(".git")) slug.resize(slug.size() - 4);
  if (slug.empty() || slug.find('/') == std::string::npos || !isSafeRelativeIndexPath(slug)) {
    return std::nullopt;
  }

  ParsedGitIndexSource out;
  out.host = host;
  out.repo_slug = slug;
  out.clone_url = scheme + "://" + std::string(authority) + "/" + slug + ".git";

  if (!frag_part.empty()) {
    const std::string decoded_ref = urlDecodeSimple(frag_part);
    if (!isSafeGitRefToken(decoded_ref)) return std::nullopt;
    out.ref = decoded_ref;
  }

  size_t qs = 0;
  while (!query_part.empty() && qs <= query_part.size()) {
    const size_t amp = query_part.find('&', qs);
    const std::string_view kv = (amp == std::string::npos)
                                    ? std::string_view(query_part).substr(qs)
                                    : std::string_view(query_part).substr(qs, amp - qs);
    if (const size_t eq = kv.find('='); eq != std::string::npos) {
      const std::string k = urlDecodeSimple(kv.substr(0, eq));
      const std::string v = urlDecodeSimple(kv.substr(eq + 1));
      if (k == "path" && !v.empty()) {
        if (!isSafeRelativeIndexPath(v)) return std::nullopt;
        out.path = v;
      } else if (k == "ref" && !v.empty()) {
        if (!isSafeGitRefToken(v)) return std::nullopt;
        out.ref = v;
      }
    }
    if (amp == std::string::npos) break;
    qs = amp + 1;
  }
  return out;
}

std::vector<std::string> extractConfigIndexes(const nlohmann::json& cfg) {
  std::vector<std::string> urls;
  if (!cfg.is_object()) return urls;
  auto pushUnique = [&](std::string raw) {
    raw = trimAscii(raw);
    if (!raw.empty() && std::find(urls.begin(), urls.end(), raw) == urls.end()) {
      urls.push_back(std::move(raw));
    }
  };
  if (cfg.contains("indexes") && cfg["indexes"].is_array()) {
    for (const auto& u : cfg["indexes"]) {
      if (u.is_string()) pushUnique(u.get<std::string>());
    }
  }
  return urls;
}

int compareSemver(std::string_view a, std::string_view b) noexcept {
  auto parseTriple = [](std::string_view s) {
    std::array<int, 3> v{0, 0, 0};
    if (!s.empty() && (s.front() == 'v' || s.front() == 'V')) s.remove_prefix(1);
    size_t idx = 0;
    size_t pos = 0;
    while (idx < 3 && pos < s.size()) {
      int n = 0;
      while (pos < s.size() && std::isdigit(static_cast<unsigned char>(s[pos]))) {
        n = n * 10 + (s[pos] - '0');
        ++pos;
      }
      v[idx++] = n;
      if (pos < s.size() && s[pos] == '.') ++pos;
      else break;
    }
    return v;
  };
  const auto va = parseTriple(a);
  const auto vb = parseTriple(b);
  for (size_t i = 0; i < 3; ++i) {
    if (va[i] != vb[i]) return (va[i] < vb[i]) ? -1 : 1;
  }
  return 0;
}

namespace {

struct ParsedSemver {
  int major = 0;
  int minor = 0;
  int patch = 0;
  int parts = 0;
  bool wildcard_major = false;
  bool wildcard_minor = false;
  bool wildcard_patch = false;
  std::string prerelease;
  bool valid = false;
};

ParsedSemver parseSemverSpec(std::string_view raw) {
  ParsedSemver out;
  std::string_view s = raw;
  while (!s.empty() && std::isspace(static_cast<unsigned char>(s.front()))) s.remove_prefix(1);
  while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back()))) s.remove_suffix(1);
  if (!s.empty() && (s.front() == 'v' || s.front() == 'V')) s.remove_prefix(1);
  if (s.empty()) return out;
  if (const size_t plus = s.find('+'); plus != std::string_view::npos) s = s.substr(0, plus);
  if (const size_t dash = s.find('-'); dash != std::string_view::npos) {
    out.prerelease = std::string(s.substr(dash + 1));
    s = s.substr(0, dash);
  }
  auto isWild = [](std::string_view seg) { return seg == "*" || seg == "x" || seg == "X"; };
  size_t pos = 0;
  int idx = 0;
  while (pos <= s.size() && idx < 3) {
    const size_t dot = s.find('.', pos);
    const std::string_view seg = (dot == std::string_view::npos) ? s.substr(pos) : s.substr(pos, dot - pos);
    if (seg.empty()) return out;
    if (isWild(seg)) {
      if (idx == 0) out.wildcard_major = true;
      else if (idx == 1) out.wildcard_minor = true;
      else out.wildcard_patch = true;
    } else {
      int n = 0;
      for (unsigned char c : seg) {
        if (!std::isdigit(c)) return out;
        n = n * 10 + (c - '0');
      }
      if (idx == 0) out.major = n;
      else if (idx == 1) out.minor = n;
      else out.patch = n;
    }
    ++idx;
    if (dot == std::string_view::npos) break;
    pos = dot + 1;
  }
  out.parts = idx;
  out.valid = (idx > 0);
  return out;
}

int comparePrerelease(std::string_view a, std::string_view b) noexcept {
  if (a.empty() && b.empty()) return 0;
  if (a.empty()) return 1;
  if (b.empty()) return -1;
  size_t pa = 0;
  size_t pb = 0;
  while (pa < a.size() && pb < b.size()) {
    const size_t da = a.find('.', pa);
    const size_t db = b.find('.', pb);
    const std::string_view sa = (da == std::string_view::npos) ? a.substr(pa) : a.substr(pa, da - pa);
    const std::string_view sb = (db == std::string_view::npos) ? b.substr(pb) : b.substr(pb, db - pb);
    auto isNum = [](std::string_view s) {
      return !s.empty() && std::all_of(s.begin(), s.end(), [](unsigned char c) { return std::isdigit(c) != 0; });
    };
    const bool na = isNum(sa);
    const bool nb = isNum(sb);
    if (na && nb) {
      int va = 0, vb = 0;
      for (char c : sa) va = va * 10 + (c - '0');
      for (char c : sb) vb = vb * 10 + (c - '0');
      if (va != vb) return va < vb ? -1 : 1;
    } else if (na != nb) {
      return na ? -1 : 1;
    } else if (sa != sb) {
      return sa < sb ? -1 : 1;
    }
    if (da == std::string_view::npos && db == std::string_view::npos) return 0;
    if (da == std::string_view::npos) return -1;
    if (db == std::string_view::npos) return 1;
    pa = da + 1;
    pb = db + 1;
  }
  return 0;
}

// 比较主次修订三元组；仅当目标边界显式声明 prerelease 且三元组相同时比较预发布标识
int compareForRange(const ParsedSemver& cur, const ParsedSemver& bound) noexcept {
  if (cur.major != bound.major) return cur.major < bound.major ? -1 : 1;
  if (cur.minor != bound.minor) return cur.minor < bound.minor ? -1 : 1;
  if (cur.patch != bound.patch) return cur.patch < bound.patch ? -1 : 1;
  if (!bound.prerelease.empty()) return comparePrerelease(cur.prerelease, bound.prerelease);
  return 0;
}

bool matchSingleComparator(const ParsedSemver& cur, std::string_view tok, bool& syntax_ok) {
  if (tok == "*" || tok == "x" || tok == "X" || tok == "any") return true;
  enum class Op { Eq, Ge, Gt, Le, Lt, Caret, Tilde };
  Op op = Op::Eq;
  if (tok.starts_with(">=")) { op = Op::Ge; tok.remove_prefix(2); }
  else if (tok.starts_with("<=")) { op = Op::Le; tok.remove_prefix(2); }
  else if (tok.starts_with(">")) { op = Op::Gt; tok.remove_prefix(1); }
  else if (tok.starts_with("<")) { op = Op::Lt; tok.remove_prefix(1); }
  else if (tok.starts_with("^")) { op = Op::Caret; tok.remove_prefix(1); }
  else if (tok.starts_with("~")) { op = Op::Tilde; tok.remove_prefix(1); }
  else if (tok.starts_with("=")) { op = Op::Eq; tok.remove_prefix(1); }

  const ParsedSemver b = parseSemverSpec(tok);
  if (!b.valid) {
    syntax_ok = false;
    return false;
  }
  if (b.wildcard_major) return true;
  if (op == Op::Eq && (b.wildcard_minor || b.parts == 1)) return cur.major == b.major;
  if (op == Op::Eq && (b.wildcard_patch || b.parts == 2)) return cur.major == b.major && cur.minor == b.minor;

  const int cmp = compareForRange(cur, b);
  switch (op) {
    case Op::Eq: return cmp == 0;
    case Op::Ge: return cmp >= 0;
    case Op::Gt: return cmp > 0;
    case Op::Le: return cmp <= 0;
    case Op::Lt: return cmp < 0;
    case Op::Caret: {
      if (cmp < 0) return false;
      ParsedSemver upper;
      if (b.major > 0) { upper.major = b.major + 1; }
      else if (b.minor > 0 || b.parts == 2) { upper.minor = b.minor + 1; }
      else { upper.patch = b.patch + 1; }
      return compareForRange(cur, upper) < 0;
    }
    case Op::Tilde: {
      if (cmp < 0) return false;
      ParsedSemver upper;
      if (b.parts == 1) { upper.major = b.major + 1; }
      else { upper.major = b.major; upper.minor = b.minor + 1; }
      return compareForRange(cur, upper) < 0;
    }
  }
  return false;
}

}  // namespace

SemverCompatResult evaluateSemverRange(std::string_view current_ver, std::string_view range_expr) {
  const std::string trimmed = trimAscii(range_expr);
  if (trimmed.empty() || trimmed == "*" || trimmed == "x" || trimmed == "X" || trimmed == "any") {
    return {true, {}};
  }
  const ParsedSemver cur = parseSemverSpec(current_ver);
  if (!cur.valid) {
    return {false, "Invalid runtime version: " + std::string(current_ver)};
  }

  // 按 || 拆分为并集子句，任一子句中全部比较器满足即视为兼容
  bool any_valid_clause = false;
  size_t pos = 0;
  while (pos <= trimmed.size()) {
    const size_t sep = trimmed.find("||", pos);
    const std::string clause = trimAscii(sep == std::string::npos ? std::string_view(trimmed).substr(pos)
                                                                  : std::string_view(trimmed).substr(pos, sep - pos));
    if (!clause.empty()) {
      std::vector<std::string> tokens;
      size_t i = 0;
      while (i < clause.size()) {
        while (i < clause.size() && (std::isspace(static_cast<unsigned char>(clause[i])) || clause[i] == ',')) ++i;
        if (i >= clause.size()) break;
        size_t j = i;
        while (j < clause.size() && !std::isspace(static_cast<unsigned char>(clause[j])) && clause[j] != ',') ++j;
        std::string tok = clause.substr(i, j - i);
        // 合并运算符与版本号之间的空格（如 ">= 0.3.0"）
        if ((tok == ">=" || tok == "<=" || tok == ">" || tok == "<" || tok == "=" || tok == "^" || tok == "~") &&
            j < clause.size()) {
          size_t k = j;
          while (k < clause.size() && std::isspace(static_cast<unsigned char>(clause[k]))) ++k;
          size_t k2 = k;
          while (k2 < clause.size() && !std::isspace(static_cast<unsigned char>(clause[k2])) && clause[k2] != ',') ++k2;
          if (k2 > k) {
            tok += clause.substr(k, k2 - k);
            j = k2;
          }
        }
        tokens.push_back(std::move(tok));
        i = j;
      }
      if (!tokens.empty()) {
        bool clause_syntax_ok = true;
        bool clause_match = true;
        for (const auto& t : tokens) {
          if (!matchSingleComparator(cur, t, clause_syntax_ok)) {
            clause_match = false;
            break;
          }
        }
        if (clause_syntax_ok) any_valid_clause = true;
        if (clause_syntax_ok && clause_match) return {true, {}};
      }
    }
    if (sep == std::string::npos) break;
    pos = sep + 2;
  }

  if (!any_valid_clause) {
    return {false, "Unsupported engines.dsh range: " + trimmed};
  }
  return {false, "Requires DSH " + trimmed + " (current: " + std::string(current_ver) + ")"};
}

std::vector<std::string> deriveRemoteReadmeCandidateUrls(std::string_view readme_url,
                                                         std::string_view repository_url,
                                                         std::string_view repo_subdir) {
  std::vector<std::string> urls;
  const std::string direct = trimAscii(readme_url);
  if (direct.starts_with("https://") || direct.starts_with("http://")) {
    urls.push_back(direct);
    return urls;
  }
  std::string repo = trimAscii(repository_url);
  if (repo.starts_with("git+")) repo.erase(0, 4);
  if (const size_t h = repo.find('#'); h != std::string::npos) repo.erase(h);
  if (const size_t q = repo.find('?'); q != std::string::npos) repo.erase(q);
  if (!repo.starts_with("https://") && !repo.starts_with("http://")) return urls;

  const size_t scheme_end = repo.find("://");
  const std::string_view rest = std::string_view(repo).substr(scheme_end + 3);
  const size_t slash = rest.find('/');
  if (slash == std::string_view::npos) return urls;
  const std::string host = lowerAscii(rest.substr(0, slash));
  std::string path(rest.substr(slash + 1));
  while (!path.empty() && path.back() == '/') path.pop_back();

  std::string subdir = trimAscii(repo_subdir);
  while (!subdir.empty() && subdir.front() == '/') subdir.erase(subdir.begin());
  while (!subdir.empty() && subdir.back() == '/') subdir.pop_back();
  if (!subdir.empty() && !isSafeRelativeIndexPath(subdir)) subdir.clear();
  const std::string dir_prefix = subdir.empty() ? std::string{} : (subdir + "/");

  if (host == "github.com") {
    std::string ref = "HEAD";
    std::string slug = path;
    if (const size_t tree_pos = path.find("/tree/"); tree_pos != std::string::npos) {
      slug = path.substr(0, tree_pos);
      std::string tail = path.substr(tree_pos + 6);
      const size_t next_sl = tail.find('/');
      if (next_sl == std::string::npos) {
        if (!tail.empty() && isSafeGitRefToken(tail)) ref = tail;
      } else {
        const std::string cand_ref = tail.substr(0, next_sl);
        const std::string cand_dir = tail.substr(next_sl + 1);
        if (isSafeGitRefToken(cand_ref)) ref = cand_ref;
        if (subdir.empty() && isSafeRelativeIndexPath(cand_dir)) subdir = cand_dir;
      }
    }
    if (slug.size() > 4 && slug.ends_with(".git")) slug.resize(slug.size() - 4);
    const size_t s1 = slug.find('/');
    if (s1 != std::string::npos && slug.find('/', s1 + 1) == std::string::npos && isSafeRelativeIndexPath(slug)) {
      const std::string dp = subdir.empty() ? std::string{} : (subdir + "/");
      urls.push_back("https://raw.githubusercontent.com/" + slug + "/" + ref + "/" + dp + "README.md");
      urls.push_back("https://raw.githubusercontent.com/" + slug + "/" + ref + "/" + dp + "readme.md");
    }
    return urls;
  }

  if (host.find("gitlab") != std::string::npos) {
    if (const size_t dash = path.find("/-/"); dash != std::string::npos) path.erase(dash);
    if (path.size() > 4 && path.ends_with(".git")) path.resize(path.size() - 4);
    if (path.find('/') != std::string::npos && isSafeRelativeIndexPath(path)) {
      urls.push_back("https://" + host + "/" + path + "/-/raw/HEAD/" + dir_prefix + "README.md");
      urls.push_back("https://" + host + "/" + path + "/-/raw/HEAD/" + dir_prefix + "readme.md");
    }
  }
  return urls;
}

RemoteReadmeResult fetchRemoteReadmeMarkdown(net::IHttpTransport& http,
                                             const std::vector<std::string>& candidate_urls,
                                             const std::filesystem::path& cache_dir,
                                             int64_t ttl_ms,
                                             std::stop_token stop) {
  RemoteReadmeResult out;
  for (const auto& url : candidate_urls) {
    if (stop.stop_requested()) break;
    if (auto cached = readFreshDiskCache(cache_dir, url, ttl_ms); cached.has_value()) {
      if (!trimAscii(*cached).empty()) {
        out.found = true;
        out.markdown = std::move(*cached);
        out.error.clear();
        return out;
      }
    }
    net::HttpRequest req;
    req.method = "GET";
    req.url = url;
    req.allow_redirects = true;
    req.block_cloud_metadata = true;
    req.idle_timeout_ms = 15'000;
    auto res = http.sendBuffered(req, stop, 512u * 1024u);
    if (!res) {
      out.error = res.error().message;
      continue;
    }
    if (res->first.status_code >= 200 && res->first.status_code < 300) {
      writeDiskCache(cache_dir, url, res->second);
      if (!trimAscii(res->second).empty()) {
        out.found = true;
        out.markdown = std::move(res->second);
        out.error.clear();
        return out;
      }
    } else if (res->first.status_code != 404) {
      out.error = "HTTP " + std::to_string(res->first.status_code);
    }
  }
  return out;
}

Result<std::filesystem::path> downloadAndVerifyRemotePackage(
    net::IHttpTransport& http,
    std::string_view url,
    std::string_view expected_sha256_hex,
    const std::filesystem::path& dest_path,
    std::stop_token stop) {
  if (!url.starts_with("https://") && !url.starts_with("http://")) {
    return Error::make(ErrorDomain::Format, "INVALID_PKG_URL", "Package URL must start with https:// or http://");
  }
  if (url.starts_with("http://") && trimAscii(expected_sha256_hex).empty()) {
    return Error::make(ErrorDomain::Format, "INSECURE_PKG_URL",
                       "Plaintext http:// package download requires expected SHA-256 verification");
  }
  net::HttpRequest req;
  req.method = "GET";
  req.url = std::string(url);
  req.allow_redirects = true;
  req.block_cloud_metadata = true;
  req.connect_timeout_ms = 15'000;
  req.idle_timeout_ms = 60'000;
  auto res = http.sendBuffered(req, stop, 64u * 1024u * 1024u);
  if (!res) return res.error();
  if (res->first.status_code < 200 || res->first.status_code >= 300) {
    return Error::make(ErrorDomain::Network, "PKG_DOWNLOAD_HTTP",
                       "HTTP " + std::to_string(res->first.status_code) + " downloading " + std::string(url));
  }
  const std::string& body = res->second;
  if (!expected_sha256_hex.empty()) {
    const std::string actual = lowerAscii(crypto::sha256Hex(body));
    const std::string want = lowerAscii(trimAscii(expected_sha256_hex));
    if (actual != want) {
      return Error::make(ErrorDomain::Format, "PKG_SHA256_MISMATCH",
                         "Package SHA-256 mismatch: expected " + want + ", got " + actual);
    }
  }
  std::error_code ec;
  std::filesystem::create_directories(compat::toNativeLongPath(dest_path.parent_path()), ec);
  const std::filesystem::path part_path = dest_path.wstring() + L".part";
  struct PartCleanup {
    std::filesystem::path p;
    bool keep = false;
    ~PartCleanup() {
      if (!keep) {
        std::error_code rem_ec;
        std::filesystem::remove(compat::toNativeLongPath(p), rem_ec);
      }
    }
  } part_guard{part_path, false};
  {
    std::ofstream ofs(compat::toNativeLongPath(part_path), std::ios::binary | std::ios::trunc);
    if (!ofs) {
      return Error::make(ErrorDomain::Io, "PKG_WRITE_FAILED", "Cannot write downloaded package file");
    }
    if (!body.empty()) ofs.write(body.data(), static_cast<std::streamsize>(body.size()));
    ofs.flush();
    if (!ofs) {
      return Error::make(ErrorDomain::Io, "PKG_WRITE_FAILED", "Disk write failed for package");
    }
  }
  std::filesystem::rename(compat::toNativeLongPath(part_path), compat::toNativeLongPath(dest_path), ec);
  if (ec) {
    std::filesystem::remove(compat::toNativeLongPath(dest_path), ec);
    ec.clear();
    std::filesystem::rename(compat::toNativeLongPath(part_path), compat::toNativeLongPath(dest_path), ec);
    if (ec) return Error::make(ErrorDomain::Io, "PKG_RENAME_FAILED", ec.message());
  }
  part_guard.keep = true;
  return dest_path;
}

Result<std::filesystem::path> checkoutGitSubdirPackage(
    std::string_view git_url,
    std::string_view ref,
    std::string_view subdir,
    const std::filesystem::path& work_dir,
    std::stop_token stop) {
  // 严格限制远程协议（拒绝 file:// 与本地路径，并显式禁掉 protocol.file.allow）
  if (!(git_url.starts_with("https://") || git_url.starts_with("ssh://")) || !isSafeGitUrlToken(git_url)) {
    return Error::make(ErrorDomain::Format, "UNSAFE_GIT_URL", "Git repository URL must use https:// or ssh://");
  }
  if (!ref.empty() && !isSafeGitRefToken(ref)) {
    return Error::make(ErrorDomain::Format, "UNSAFE_GIT_REF", "Invalid Git ref");
  }
  if (!subdir.empty() && !isSafeRelativeIndexPath(subdir)) {
    return Error::make(ErrorDomain::Format, "UNSAFE_GIT_SUBDIR", "Invalid Git subdir path");
  }
  std::error_code ec;
  std::filesystem::create_directories(compat::toNativeLongPath(work_dir.parent_path()), ec);
  exec::LocalWorld world(work_dir.parent_path(), agent::SandboxMode::DangerFullAccess);

  const std::string safe_prefix = std::string(kGitSafePrefix) + "-c protocol.file.allow=never ";
  const bool is_sha40 =
      ref.size() == 40 &&
      std::all_of(ref.begin(), ref.end(), [](unsigned char c) { return std::isxdigit(c) != 0; });

  const std::string q_url = shellSingleQuoteLocal(git_url);
  const std::string q_dir = shellSingleQuoteLocal(utf::wideToUtf8(work_dir.wstring()));
  if (is_sha40) {
    std::filesystem::create_directories(compat::toNativeLongPath(work_dir), ec);
    exec::LocalWorld repo_world(work_dir, agent::SandboxMode::DangerFullAccess);
    const std::string q_ref = shellSingleQuoteLocal(ref);
    auto r1 = repo_world.runCommand({safe_prefix + "init --quiet", {}, 15'000, 1024u * 1024u, true}, stop);
    auto r2 = (r1 && r1->exit_code == 0)
                  ? repo_world.runCommand({safe_prefix + "remote add origin " + q_url, {}, 15'000, 1024u * 1024u, true}, stop)
                  : r1;
    auto r3 = (r2 && r2->exit_code == 0)
                  ? repo_world.runCommand({safe_prefix + "fetch --quiet --depth 1 origin " + q_ref, {}, 45'000, 4u * 1024u * 1024u, true}, stop)
                  : r2;
    auto r4 = (r3 && r3->exit_code == 0)
                  ? repo_world.runCommand({safe_prefix + "checkout --quiet FETCH_HEAD", {}, 15'000, 1024u * 1024u, true}, stop)
                  : r3;
    if (!r4 || r4->exit_code != 0) {
      return Error::make(ErrorDomain::Network, "GIT_CLONE_FAILED",
                         "Failed fetching commit " + std::string(ref) + " from " + std::string(git_url));
    }
  } else {
    std::string cmd = safe_prefix + "clone --quiet --depth 1 ";
    if (!ref.empty() && ref != "HEAD") {
      cmd += "--branch " + shellSingleQuoteLocal(ref) + " ";
    }
    cmd += "-- " + q_url + " " + q_dir;
    auto cr = world.runCommand({std::move(cmd), {}, 45'000, 4u * 1024u * 1024u, true}, stop);
    if (!cr || cr->exit_code != 0) {
      return Error::make(ErrorDomain::Network, "GIT_CLONE_FAILED",
                         "Failed cloning plugin repo: " + std::string(git_url));
    }
  }
  const std::filesystem::path target = subdir.empty() ? work_dir : (work_dir / utf::utf8ToWide(subdir));
  if (!std::filesystem::exists(compat::toNativeLongPath(target), ec)) {
    return Error::make(ErrorDomain::Io, "GIT_SUBDIR_MISSING", "Plugin subdir not found: " + std::string(subdir));
  }
  return target;
}

std::optional<std::string> readFreshDiskCache(const std::filesystem::path& cache_dir,
                                              std::string_view cache_key,
                                              int64_t ttl_ms) {
  const std::filesystem::path p = cache_dir / (crypto::sha256Hex(cache_key).substr(0, 24) + ".cache");
  std::error_code ec;
  if (!std::filesystem::exists(compat::toNativeLongPath(p), ec)) return std::nullopt;
  if (ttl_ms > 0) {
    const auto wt = std::filesystem::last_write_time(compat::toNativeLongPath(p), ec);
    if (!ec) {
      const auto age = std::chrono::file_clock::now() - wt;
      if (std::chrono::duration_cast<std::chrono::milliseconds>(age).count() > ttl_ms) {
        return std::nullopt;
      }
    }
  }
  std::ifstream ifs(compat::toNativeLongPath(p), std::ios::binary);
  if (!ifs) return std::nullopt;
  std::ostringstream oss;
  oss << ifs.rdbuf();
  return oss.str();
}

void writeDiskCache(const std::filesystem::path& cache_dir,
                    std::string_view cache_key,
                    std::string_view payload) {
  std::error_code ec;
  std::filesystem::create_directories(compat::toNativeLongPath(cache_dir), ec);
  const std::filesystem::path p = cache_dir / (crypto::sha256Hex(cache_key).substr(0, 24) + ".cache");
  std::ofstream ofs(compat::toNativeLongPath(p), std::ios::binary | std::ios::trunc);
  if (ofs && !payload.empty()) {
    ofs.write(payload.data(), static_cast<std::streamsize>(payload.size()));
  }
}

}  // namespace dsh::plugin::market
