#include "plugin/services/host_query_service.h"

#include "agent/surface.h"
#include "base/crypto.h"
#include "base/utf.h"
#include "compat/paths.h"
#include "proto/rpc/jsonrpc_peer.h"

#include "plugin/services/host_query_internal.h"

#include <algorithm>
#include <chrono>
#include <cctype>
#include <climits>
#include <cmath>
#include <cstdlib>
#include <cstdint>
#include <cwctype>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <optional>
#include <set>
#include <string>
#include <system_error>
#include <unordered_set>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#endif

namespace dsh::plugin::host_query {
using namespace detail;

namespace {

// ---- 工作区路径搜索与 .gitignore 常用规则 ----

struct IgnoreRule {
  std::string pattern;
  std::string base;  // 声明该规则的目录相对路径（根为空）
  bool negated = false;
  bool dir_only = false;
  bool anchored = false;
};

void appendIgnoreFileRules(const fs::path& file, const std::string& base, const std::string& path_prefix,
                           std::vector<IgnoreRule>& rules) {
  std::ifstream in(compat::toNativeLongPath(file), std::ios::binary);
  if (!in.is_open()) return;
  std::string line;
  while (std::getline(in, line)) {
    if (!line.empty() && line.back() == '\r') line.pop_back();
    size_t b = 0, e = line.size();
    while (b < e && (line[b] == ' ' || line[b] == '\t')) ++b;
    while (e > b && (line[e - 1] == ' ' || line[e - 1] == '\t') &&
           !(e > b + 1 && line[e - 2] == '\\')) --e;
    if (b >= e) continue;
    std::string pat = line.substr(b, e - b);
    if (pat[0] == '#') continue;
    bool escaped_bang = false;
    if (pat[0] == '\\' && pat.size() > 1 && (pat[1] == '#' || pat[1] == '!')) {
      escaped_bang = pat[1] == '!';
      pat.erase(0, 1);
    }
    // 转义尾空格（foo\ ）归一为字面空格。
    for (size_t k = 0; k + 1 < pat.size();) {
      if (pat[k] == '\\' && pat[k + 1] == ' ') { pat.erase(k, 1); }
      ++k;
    }
    IgnoreRule rule;
    rule.base = base;
    if (!escaped_bang && pat[0] == '!') {
      rule.negated = true;
      pat.erase(0, 1);
    }
    if (pat.empty()) continue;
    if (pat.back() == '/') {
      rule.dir_only = true;
      pat.pop_back();
      if (pat.empty()) continue;
    }
    const bool anchored = pat[0] == '/' || pat.find('/') != std::string::npos;
    if (pat[0] == '/') pat.erase(0, 1);
    if (pat.empty()) continue;
    // 祖先目录的锚定 pattern 相对该祖先；仅当它指向工作区根内部时剥掉 scope 前缀。
    if (anchored && !path_prefix.empty()) {
      const std::string lead = path_prefix + "/";
      if (pat.rfind(lead, 0) != 0) continue;
      pat.erase(0, lead.size());
    }
    rule.anchored = anchored;
    rule.pattern = std::move(pat);
    rules.push_back(std::move(rule));
  }
}

std::string trimAsciiSpace(std::string_view s) {
  size_t b = 0, e = s.size();
  while (b < e && (s[b] == ' ' || s[b] == '\t')) ++b;
  while (e > b && (s[e - 1] == ' ' || s[e - 1] == '\t')) --e;
  return std::string(s.substr(b, e - b));
}

// 读取单个 git config 的 core.excludesFile（支持常见 [core] + key = value 写法）。
bool readExcludesFileFromConfig(const fs::path& file, std::string& value) {
  std::ifstream in(compat::toNativeLongPath(file), std::ios::binary);
  if (!in.is_open()) return false;
  std::string line, section;
  bool found = false;
  while (std::getline(in, line)) {
    if (!line.empty() && line.back() == '\r') line.pop_back();
    const std::string t = trimAsciiSpace(line);
    if (t.empty() || t[0] == '#' || t[0] == ';') continue;
    if (t.front() == '[') {
      const size_t close = t.find(']');
      std::string name = close == std::string::npos ? t.substr(1) : t.substr(1, close - 1);
      const size_t quote = name.find('"');
      if (quote != std::string::npos) name = name.substr(0, quote);
      std::transform(name.begin(), name.end(), name.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
      section = trimAsciiSpace(name);
      continue;
    }
    if (section != "core") continue;
    const size_t eq = t.find('=');
    const std::string key = eq == std::string::npos ? trimAsciiSpace(t)
                                                     : trimAsciiSpace(std::string_view(t).substr(0, eq));
    std::string k = key;
    std::transform(k.begin(), k.end(), k.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    if (k != "excludesfile") continue;
    value = eq == std::string::npos ? std::string() : trimAsciiSpace(std::string_view(t).substr(eq + 1));
    if (value.size() >= 2 && value.front() == '"' && value.back() == '"') value = value.substr(1, value.size() - 2);
    found = true;
  }
  return found;
}

std::string expandHomePath(std::string p) {
  if (p == "~" || p.rfind("~/", 0) == 0 || p.rfind("~\\", 0) == 0) {
    const char* home = std::getenv("HOME");
    if (!home || !*home) home = std::getenv("USERPROFILE");
    if (home && *home) return std::string(home) + p.substr(1);
  }
  return p;
}

// 使用 ripgrep 的原生 ignore 规则；此处补齐 Git 全局 exclude：core.excludesFile 或 ~/.config/git/ignore。
void appendGlobalGitignoreRules(const fs::path& repo_root, const std::string& base, std::vector<IgnoreRule>& rules) {
  std::string configured;
  bool got = false;
  if (!repo_root.empty()) {
    std::error_code ec;
    const fs::path dot_git = repo_root / ".git";
    if (fs::is_directory(dot_git, ec)) {
      got = readExcludesFileFromConfig(dot_git / "config", configured);
    } else if (fs::is_regular_file(dot_git, ec)) {
      std::ifstream in(compat::toNativeLongPath(dot_git), std::ios::binary);
      std::string line;
      if (std::getline(in, line) && line.rfind("gitdir:", 0) == 0) {
        const fs::path gitdir = fs::path(pathFromUtf8(trimAsciiSpace(std::string_view(line).substr(7))));
        got = readExcludesFileFromConfig((gitdir.is_absolute() ? gitdir : repo_root / gitdir) / "config", configured);
      }
    }
  }
  if (!got) {
    const char* xdg = std::getenv("XDG_CONFIG_HOME");
    const char* home = std::getenv("HOME");
    if (!home || !*home) home = std::getenv("USERPROFILE");
    if (xdg && *xdg) got = readExcludesFileFromConfig(fs::path(pathFromUtf8(xdg)) / "git" / "config", configured);
    if (!got && home && *home) got = readExcludesFileFromConfig(fs::path(pathFromUtf8(home)) / ".gitconfig", configured);
  }
  std::string path = configured;
  if (!got || path.empty()) {
    const char* xdg = std::getenv("XDG_CONFIG_HOME");
    const char* home = std::getenv("HOME");
    if (!home || !*home) home = std::getenv("USERPROFILE");
    if (xdg && *xdg) path = std::string(xdg) + "/git/ignore";
    else if (home && *home) path = std::string(home) + "/.config/git/ignore";
  }
  path = expandHomePath(path);
  if (!path.empty()) appendIgnoreFileRules(pathFromUtf8(path), base, std::string(), rules);
}

// 读取当前目录与父仓库的 ignore 文件：全局 exclude、.gitignore/.ignore、祖先 .gitignore、.git/info/exclude。
// 复杂转义仍按简化子集处理。
void appendGitignoreRules(const fs::path& dir, const std::string& base, std::vector<IgnoreRule>& rules) {
  if (!base.empty()) {
    appendIgnoreFileRules(dir / ".gitignore", base, std::string(), rules);
    appendIgnoreFileRules(dir / ".ignore", base, std::string(), rules);
    return;
  }
  fs::path repo_root = dir;
  std::error_code ec;
  for (int depth = 0; depth < 16 && !fs::exists(repo_root / ".git", ec); ++depth) {
    const fs::path parent = repo_root.parent_path();
    if (parent.empty() || parent == repo_root) { repo_root.clear(); break; }
    repo_root = parent;
  }
  // 全局 exclude 只在这里（根帧 base 为空）加载一次，始终先于仓库/目录 .gitignore；子帧在函数开头早返回。
  appendGlobalGitignoreRules(repo_root, base, rules);
  if (repo_root.empty() || !fs::exists(repo_root / ".git", ec)) {
    appendIgnoreFileRules(dir / ".gitignore", base, std::string(), rules);
    appendIgnoreFileRules(dir / ".ignore", base, std::string(), rules);
    return;
  }
  auto prefixFor = [&](const fs::path& ancestor) {
    std::error_code rel_ec;
    std::string prefix = pathToUtf8(fs::relative(dir, ancestor, rel_ec));
    if (rel_ec) return std::string();
    std::replace(prefix.begin(), prefix.end(), '\\', '/');
    if (prefix == ".") prefix.clear();
    return prefix;
  };
  // exclude 优先级低于 .gitignore，所以先装 exclude，再按从外到内装祖先与当前目录。
  appendIgnoreFileRules(repo_root / ".git" / "info" / "exclude", base, prefixFor(repo_root), rules);
  if (repo_root != dir) {
    std::vector<fs::path> ancestors;
    for (fs::path p = dir.parent_path(); !p.empty(); p = p.parent_path()) {
      ancestors.push_back(p);
      if (p == repo_root) break;
      const fs::path parent = p.parent_path();
      if (parent.empty() || parent == p) break;
    }
    std::reverse(ancestors.begin(), ancestors.end());
    for (const auto& p : ancestors) {
      const std::string prefix = prefixFor(p);
      appendIgnoreFileRules(p / ".gitignore", base, prefix, rules);
      appendIgnoreFileRules(p / ".ignore", base, prefix, rules);
    }
  }
  appendIgnoreFileRules(dir / ".gitignore", base, std::string(), rules);
  appendIgnoreFileRules(dir / ".ignore", base, std::string(), rules);
}

bool globMatchRec(std::string_view p, std::string_view t, size_t pi, size_t ti,
                  std::set<std::pair<size_t, size_t>>& failed) {
  const auto key = std::make_pair(pi, ti);
  if (failed.contains(key)) return false;
  bool result = false;
  if (pi == p.size()) {
    result = (ti == t.size());
  } else if (p[pi] == '*') {
    // 只有完整路径段的 ** 才跨目录；其它连续 * 等同单个 *（不匹配 '/'）
    const bool whole_segment = pi + 1 < p.size() && p[pi + 1] == '*' &&
                               (pi == 0 || p[pi - 1] == '/') &&
                               (pi + 2 == p.size() || p[pi + 2] == '/');
    if (whole_segment) {
      // ** 可匹配任意字符（含 '/'）；"**/" 也可匹配零层目录。
      if (pi + 2 < p.size() && p[pi + 2] == '/' && globMatchRec(p, t, pi + 3, ti, failed)) result = true;
      if (!result && globMatchRec(p, t, pi + 2, ti, failed)) result = true;
      if (!result && ti < t.size() && globMatchRec(p, t, pi, ti + 1, failed)) result = true;
    } else {
      if (globMatchRec(p, t, pi + 1, ti, failed)) result = true;
      if (!result && ti < t.size() && t[ti] != '/' && globMatchRec(p, t, pi, ti + 1, failed)) result = true;
    }
  } else if (p[pi] == '?') {
    result = ti < t.size() && t[ti] != '/' && globMatchRec(p, t, pi + 1, ti + 1, failed);
  } else if (p[pi] == '[') {
    size_t close = p.find(']', pi + 1);
    if (close != std::string_view::npos && ti < t.size() && t[ti] != '/') {
      bool negate = false;
      size_t k = pi + 1;
      if (k < close && (p[k] == '!' || p[k] == '^')) { negate = true; ++k; }
      const char ch = t[ti];
      bool hit = false;
      while (k < close) {
        if (k + 2 < close && p[k + 1] == '-') {
          if (ch >= p[k] && ch <= p[k + 2]) hit = true;
          k += 3;
        } else {
          if (ch == p[k]) hit = true;
          ++k;
        }
      }
      if (hit != negate) result = globMatchRec(p, t, close + 1, ti + 1, failed);
    }
  } else if (ti < t.size() && p[pi] == t[ti]) {
    result = globMatchRec(p, t, pi + 1, ti + 1, failed);
  }
  if (!result) failed.insert(key);
  return result;
}

bool globMatch(std::string_view pattern, std::string_view text) {
  std::set<std::pair<size_t, size_t>> failed;
  return globMatchRec(pattern, text, 0, 0, failed);
}

std::vector<std::string> splitSlash(std::string_view rel) {
  std::vector<std::string> out;
  size_t start = 0;
  while (start <= rel.size()) {
    size_t pos = rel.find('/', start);
    if (pos == std::string_view::npos) pos = rel.size();
    if (pos > start) out.emplace_back(rel.substr(start, pos - start));
    if (pos == rel.size()) break;
    start = pos + 1;
  }
  return out;
}

bool matchesIgnoreRule(const IgnoreRule& rule, const std::string& rel, bool is_dir) {
  std::string_view r = rel;
  if (!rule.base.empty()) {
    if (r.size() <= rule.base.size() || r.compare(0, rule.base.size(), rule.base) != 0) return false;
    if (r[rule.base.size()] != '/') return false;
    r.remove_prefix(rule.base.size() + 1);
  }
  if (r.empty()) return false;
  if (!rule.anchored) {
    const auto comps = splitSlash(r);
    if (rule.dir_only) {
      const size_t count = is_dir ? comps.size() : (comps.empty() ? 0 : comps.size() - 1);
      for (size_t i = 0; i < count; ++i) {
        if (globMatch(rule.pattern, comps[i])) return true;
      }
      return false;
    }
    for (const auto& c : comps) {
      if (globMatch(rule.pattern, c)) return true;
    }
    return false;
  }
  if (rule.dir_only) {
    size_t pos = 0;
    while ((pos = r.find('/', pos)) != std::string_view::npos) {
      if (globMatch(rule.pattern, r.substr(0, pos))) return true;
      ++pos;
    }
    return is_dir && globMatch(rule.pattern, r);
  }
  return globMatch(rule.pattern, r);
}

bool isIgnoredPath(const std::string& rel, bool is_dir, const std::vector<IgnoreRule>& rules) {
  bool ignored = false;
  for (const auto& rule : rules) {
    if (matchesIgnoreRule(rule, rel, is_dir)) ignored = !rule.negated;
  }
  return ignored;
}

bool excluded(const std::vector<std::string>& rules, const std::string& rel, const std::string& name) {
  for (const auto& r : rules) {
    if (r.empty()) continue;
    if (r.find('/') != std::string::npos) {
      if (rel == r) return true;
    } else if (name == r) {
      return true;
    }
  }
  return false;
}

bool hardSkipDir(const std::string& name) {
  // 始终按 VCS 名排除元数据目录（即使 --no-ignore）；其余目录由 ignore 规则决定。
  return name == ".git" || name == ".svn" || name == ".hg" || name == ".bzr" || name == ".jj" || name == ".sl";
}


}  // namespace

namespace detail {

nlohmann::json actionSearchLocal(const fs::path& search_root, const std::string& requested_path,
                                 const nlohmann::json& params) {
  const std::string query = trimJsWhitespace(params.contains("query") && params["query"].is_string()
                                                  ? params["query"].get<std::string>()
                                                  : std::string());
  if (query.empty()) fail("gateway/bad-request", "query must not be blank");
  const std::string qfolded = caseFoldUtf8(query);
  const bool by_path = query.find('/') != std::string::npos;
  const bool include_hidden = params.value("includeHidden", false);
  const bool respect_gitignore = params.value("respectGitignore", true);
  std::vector<std::string> excluded_paths;
  if (params.contains("excludedPaths") && params["excludedPaths"].is_array()) {
    for (const auto& e : params["excludedPaths"]) {
      if (e.is_string()) excluded_paths.push_back(e.get<std::string>());
    }
  }
  std::error_code ec;
  const fs::file_status root_st = fs::status(search_root, ec);
  if (ec || !fs::exists(root_st)) {
    fail("workspace-file/not-found", "no entry at \"" + requested_path + "\"", {{"path", requested_path}});
  }
  if (!fs::is_directory(root_st)) {
    fail("workspace-file/not-directory", "\"" + requested_path + "\" is a " + statusKind(root_st),
         {{"path", requested_path}, {"kind", statusKind(root_st)}});
  }

  struct Match {
    std::string path;
    std::string type;
  };
  struct Frame {
    fs::path dir;
    std::string rel;
    std::vector<IgnoreRule> rules;
  };
  std::set<std::string> hit_paths;
  std::vector<Match> matches;
  std::vector<Frame> stack;
  Frame root_frame{search_root, std::string(), {}};
  if (respect_gitignore) appendGitignoreRules(search_root, std::string(), root_frame.rules);
  stack.push_back(std::move(root_frame));

  size_t visited = 0;   // 已计入的「文件」数（maxEntries 只计文件）
  size_t scanned = 0;   // 扫描到的条目数（含目录），仅用于 deadline 采样
  bool truncated = false;
  bool incomplete = false;
  bool stop_scan = false;
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(kSearchTimeBudgetMs);

  while (!stack.empty() && !stop_scan) {
    if (std::chrono::steady_clock::now() > deadline) {
      // search 超时报 workspace-file/search-failed，而不是带 incomplete 的成功结果
      fail("workspace-file/search-failed", "Workspace file search timed out; narrow the workspace", {});
    }
    Frame frame = std::move(stack.back());
    stack.pop_back();
    std::error_code dec;
    fs::directory_iterator it(frame.dir, fs::directory_options::skip_permission_denied, dec);
    if (dec) {
      incomplete = true;
      continue;
    }
    // 按 --sort=path 语义：目录项先按名字排序再遍历，10 万文件上限截断的是排序后的前缀
    std::vector<fs::directory_entry> entries;
    for (fs::directory_iterator end; it != end; it.increment(dec)) {
      if (dec) {
        incomplete = true;
        break;
      }
      entries.push_back(*it);
    }
    std::stable_sort(entries.begin(), entries.end(), [](const fs::directory_entry& a, const fs::directory_entry& b) {
      return a.path().filename().native() < b.path().filename().native();
    });
    std::vector<Frame> child_frames;
    for (const fs::directory_entry& de : entries) {
      ++scanned;
      if ((scanned & 255u) == 0 && std::chrono::steady_clock::now() > deadline) {
        fail("workspace-file/search-failed", "Workspace file search timed out; narrow the workspace", {});
      }
      const std::string name = pathToUtf8(de.path().filename());
      std::string rel = frame.rel;
      if (!rel.empty()) rel.push_back('/');
      rel += name;
      std::error_code sec;
      const bool is_link = de.is_symlink(sec);
      if (sec) { incomplete = true; continue; }
      if (is_link) continue;  // search 不跟随符号链接，避免环与工作区外读取
      const fs::file_status est = de.status(sec);
      if (sec) { incomplete = true; continue; }
      const bool is_dir = fs::is_directory(est);
      if (is_dir && hardSkipDir(name)) continue;
      if (!include_hidden && !name.empty() && name.front() == '.') continue;
      if (excluded(excluded_paths, rel, name)) continue;
      const bool ignored = respect_gitignore && isIgnoredPath(rel, is_dir, frame.rules);
      if (is_dir) {
        // git/rg 语义：父目录已被忽略，其内文件不能靠 ! 规则复活，直接不进入
        if (ignored) continue;
        Frame child{de.path(), rel, frame.rules};
        if (respect_gitignore) appendGitignoreRules(de.path(), rel, child.rules);
        // 目录不直接成为命中项：只从命中的文件推导祖先目录（空目录/符号链接不出现）。
        child_frames.push_back(std::move(child));
      } else {
        if (ignored) continue;
        if (visited >= kMaxSearchEntries) {
          incomplete = true;
          stop_scan = true;
          break;
        }
        ++visited;
        const bool match = by_path ? containsFolded(rel, qfolded) : containsFolded(name, qfolded);
        if (match && hit_paths.insert(rel).second) matches.push_back({rel, statusKind(est)});
        // 祖先目录同上参与匹配，只有自身也命中 query 才作为 directory 收录
        for (std::string_view anc = rel; ;) {
          if (std::chrono::steady_clock::now() > deadline) {
            fail("workspace-file/search-failed", "Workspace file search timed out; narrow the workspace", {});
          }
          const size_t slash = anc.rfind('/');
          if (slash == std::string_view::npos) break;
          anc = anc.substr(0, slash);
          const size_t head = anc.rfind('/');
          const std::string_view anc_name = anc.substr(head == std::string_view::npos ? 0 : head + 1);
          const bool anc_match = by_path ? containsFolded(anc, qfolded) : containsFolded(anc_name, qfolded);
          if (!anc_match) continue;
          const std::string anc_str(anc);
          if (hit_paths.insert(anc_str).second) matches.push_back({anc_str, "directory"});
        }
        if (stop_scan) break;
      }
    }
    // 逆序压栈：出栈时子目录按名字升序 DFS
    for (auto rit = child_frames.rbegin(); rit != child_frames.rend(); ++rit) stack.push_back(std::move(*rit));
  }
  // 先对全部结果按深度+路径排序，再取前 maxResults 条并置 truncated
  std::stable_sort(matches.begin(), matches.end(), [](const Match& a, const Match& b) {
    const auto da = std::count(a.path.begin(), a.path.end(), '/');
    const auto db = std::count(b.path.begin(), b.path.end(), '/');
    if (da != db) return da < db;
    return a.path < b.path;
  });
  if (matches.size() > kMaxSearchResults) {
    truncated = true;
    matches.resize(kMaxSearchResults);
  }
  nlohmann::json arr = nlohmann::json::array();
  for (const auto& m : matches) arr.push_back({{"path", m.path}, {"type", m.type}});
  return {{"matches", std::move(arr)}, {"truncated", truncated}, {"incomplete", incomplete}};
}

}  // namespace detail

}  // namespace dsh::plugin::host_query
