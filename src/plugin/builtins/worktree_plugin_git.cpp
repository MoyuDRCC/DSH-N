#include "plugin/builtins/worktree_plugin_internal.h"

#include "base/crypto.h"
#include "base/utf.h"
#include "exec/world/local_world.h"

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <stop_token>
#include <string>
#include <string_view>

namespace dsh::plugin::worktree_detail {

// 本机 Shell 单引号字面量转义（Windows PowerShell 双写 ''，POSIX 单引号转义 '\''）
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

std::string trimLine(std::string s) {
  while (!s.empty() && (s.back() == '\r' || s.back() == '\n' || s.back() == ' ' || s.back() == '\t')) {
    s.pop_back();
  }
  size_t b = 0;
  while (b < s.size() && (s[b] == ' ' || s[b] == '\t')) ++b;
  return b > 0 ? s.substr(b) : s;
}

// 规范化并判断 candidate 是否位于 root 目录本身或其子路径内（Windows 忽略大小写，统一斜杠与目录边界）
bool isWithinPath(std::string_view root, std::string_view candidate) {
  auto norm = [](std::string_view p) {
    std::string out(p);
    std::replace(out.begin(), out.end(), '\\', '/');
    while (out.size() > 1 && out.back() == '/') {
      if (out.size() == 3 && out[1] == ':') break;
      out.pop_back();
    }
#if defined(_WIN32)
    for (char& c : out) {
      if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    }
#endif
    return out;
  };
  const std::string r = norm(root);
  const std::string c = norm(candidate);
  if (r.empty() || c.empty()) return false;
  if (c == r) return true;
  if (c.size() <= r.size() || !c.starts_with(r)) return false;
  return r.back() == '/' || c[r.size()] == '/';
}

// 校验并规范化分支名：允许保留 '/' 层级（如 feat/login-retry），严格拦截路径穿越与危险元字符
Result<std::string> validateWorktreeBranch(std::string_view raw) {
  std::string br = trimLine(std::string(raw));
  if (br.empty()) {
    return "dsh-" + crypto::randomUuidV4().substr(0, 8);
  }
  if (br.front() == '-' || br.front() == '/' || br.back() == '/' || br.back() == '.' ||
      br.find("..") != std::string::npos || br.find("@{") != std::string::npos) {
    return Error::make(ErrorDomain::Tool, "WORKTREE_INVALID_ARGUMENT",
                       "Invalid worktree branch name: " + br);
  }
  for (unsigned char c : br) {
    if (c <= 0x20 || c == 0x7F || c == '\\' || c == ':' || c == '*' || c == '?' || c == '[' ||
        c == '~' || c == '^' || c == '"' || c == '\'' || c == '`' || c == '$' || c == ';' ||
        c == '&' || c == '|' || c == '<' || c == '>') {
      return Error::make(ErrorDomain::Tool, "WORKTREE_INVALID_ARGUMENT",
                         "Disallowed character in worktree branch name: " + br);
    }
  }

  size_t start = 0;
  while (start <= br.size()) {
    const size_t slash = br.find('/', start);
    const std::string_view seg = (slash == std::string::npos)
                                     ? std::string_view(br).substr(start)
                                     : std::string_view(br).substr(start, slash - start);
    if (seg.empty() || seg == "." || seg == ".." || seg.front() == '.' || seg.ends_with(".lock")) {
      return Error::make(ErrorDomain::Tool, "WORKTREE_INVALID_ARGUMENT",
                         "Invalid path segment in worktree branch name: " + br);
    }
    if (slash == std::string::npos) break;
    start = slash + 1;
  }
  return br;
}

// 校验并清洗 Git 基准引用（保留 origin/main、v1.0.0、HEAD~1 等合法分隔符，阻断前导 - 与命令注入字符）
Result<std::string> validateGitRef(std::string_view raw) {
  const std::string trimmed = trimLine(std::string(raw));
  if (trimmed.empty()) return std::string{"HEAD"};
  if (trimmed.front() == '-' || trimmed.find("..") != std::string::npos) {
    return Error::make(ErrorDomain::Tool, "INVALID_GIT_REF",
                       "Invalid base Git ref: " + trimmed);
  }
  for (unsigned char c : trimmed) {
    const bool ok = std::isalnum(c) || c == '/' || c == '.' || c == '-' || c == '_' || c == '~' || c == '^';
    if (!ok) {
      return Error::make(ErrorDomain::Tool, "INVALID_GIT_REF",
                         "Disallowed character in base Git ref: " + trimmed);
    }
  }
  return trimmed;
}

// 确保 .agents/worktrees 已写入公共 Git 目录的 info/exclude，避免未跟踪工作树污染 git status
void ensureWorktreesExcluded(exec::LocalWorld& probe_world,
                             const std::filesystem::path& repo_path,
                             const std::string& repo_root_utf8,
                             std::stop_token stop) {
  std::filesystem::path git_common = repo_path / ".git";
  if (auto gd = probe_world.runCommand({std::string(kGitSafePrefix) + "rev-parse --git-common-dir", repo_root_utf8, 8000}, stop);
      gd && gd->exit_code == 0) {
    const std::string raw_gd = trimLine(gd->stdout_text);
    if (!raw_gd.empty()) {
      std::filesystem::path cand(utf::utf8ToWide(raw_gd));
      git_common = cand.is_absolute() ? cand : (repo_path / cand);
    }
  }

  std::error_code ec;
  const std::filesystem::path info_dir = git_common.lexically_normal() / "info";
  std::filesystem::create_directories(info_dir, ec);
  const std::filesystem::path exclude_file = info_dir / "exclude";

  std::string existing;
  {
    std::ifstream fin(exclude_file, std::ios::binary);
    if (fin.is_open()) {
      existing.assign(std::istreambuf_iterator<char>(fin), std::istreambuf_iterator<char>());
    }
  }
  if (existing.find(".agents/worktrees") != std::string::npos) return;

  std::ofstream fout(exclude_file, std::ios::binary | std::ios::app);
  if (fout.is_open()) {
    if (!existing.empty() && existing.back() != '\n') fout.put('\n');
    fout.write(".agents/worktrees/\n", 19);
  }
}

nlohmann::json makeCreatedPayload(const std::string& wt_path,
                                  const std::string& branch,
                                  const std::string& base_commit,
                                  const std::string& repo_root) {
  return {{"path", wt_path},
          {"branch", branch.empty() ? std::string{"HEAD"} : branch},
          {"baseCommit", base_commit},
          {"repositoryRoot", repo_root}};
}

bool isPathStrictlyInsidePool(const std::filesystem::path& wt_path, const std::filesystem::path& repo_path) {
  std::error_code ec;
  const auto pool_norm = std::filesystem::weakly_canonical(repo_path / ".agents" / "worktrees", ec);
  const auto wt_norm = std::filesystem::weakly_canonical(wt_path, ec);
  if (pool_norm.empty() || wt_norm.empty() || wt_norm == pool_norm) return false;
  auto pit = pool_norm.begin();
  auto wit = wt_norm.begin();
  for (; pit != pool_norm.end() && wit != wt_norm.end(); ++pit, ++wit) {
    if (*pit != *wit) return false;
  }
  return pit == pool_norm.end() && wit != wt_norm.end();
}

}  // namespace dsh::plugin::worktree_detail
