#include "exec/world/linked_worktree.h"

#include "base/utf.h"
#include "compat/paths.h"

#include <algorithm>
#include <cctype>
#include <fstream>
#include <string>

namespace dsh::exec {

namespace {

constexpr size_t kMaxPointerBytes = 8192;

std::string trimAscii(std::string_view s) {
  while (!s.empty() && (s.front() == ' ' || s.front() == '\t' || s.front() == '\r' || s.front() == '\n')) {
    s.remove_prefix(1);
  }
  while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r' || s.back() == '\n')) {
    s.remove_suffix(1);
  }
  return std::string(s);
}

std::optional<std::string> readPointerFile(const std::filesystem::path& file_path) {
  std::error_code ec;
  const auto native = compat::toNativeLongPath(file_path);
  const auto st = std::filesystem::symlink_status(native, ec);
  if (ec || !std::filesystem::is_regular_file(st)) return std::nullopt;
  const auto sz = std::filesystem::file_size(native, ec);
  if (ec || sz == 0 || sz > kMaxPointerBytes) return std::nullopt;
  std::ifstream in(native, std::ios::binary);
  if (!in.is_open()) return std::nullopt;
  std::string buf(static_cast<size_t>(sz), '\0');
  in.read(buf.data(), static_cast<std::streamsize>(sz));
  if (!in) return std::nullopt;
  std::string trimmed = trimAscii(buf);
  if (trimmed.empty()) return std::nullopt;
  return trimmed;
}

std::optional<std::filesystem::path> resolveExistingDir(const std::filesystem::path& base,
                                                        std::string_view rel_or_abs) {
  std::error_code ec;
  std::filesystem::path p(utf::utf8ToWide(rel_or_abs));
  if (p.is_relative()) p = base / p;
  auto canon = std::filesystem::canonical(p, ec);
  if (ec || !std::filesystem::is_directory(canon, ec)) return std::nullopt;
  return canon;
}

std::optional<std::filesystem::path> resolveCanonicalPath(const std::filesystem::path& base,
                                                          std::string_view rel_or_abs) {
  std::error_code ec;
  std::filesystem::path p(utf::utf8ToWide(rel_or_abs));
  if (p.is_relative()) p = base / p;
  auto canon = std::filesystem::weakly_canonical(p, ec);
  if (ec || canon.empty()) return std::nullopt;
  return canon;
}

bool isWithinPath(const std::filesystem::path& root, const std::filesystem::path& candidate) {
  std::error_code ec;
  const auto rel = std::filesystem::relative(candidate, root, ec);
  if (ec) return false;
  if (rel.empty() || rel == ".") return true;
  auto it = rel.begin();
  return it != rel.end() && *it != "..";
}

bool pathsEqual(const std::filesystem::path& a, const std::filesystem::path& b) {
  std::error_code ec;
  if (std::filesystem::equivalent(a, b, ec) && !ec) return true;
#if defined(_WIN32)
  std::wstring sa = a.lexically_normal().wstring();
  std::wstring sb = b.lexically_normal().wstring();
  std::transform(sa.begin(), sa.end(), sa.begin(), ::towlower);
  std::transform(sb.begin(), sb.end(), sb.begin(), ::towlower);
  return sa == sb;
#else
  return a.lexically_normal() == b.lexically_normal();
#endif
}

bool isValidCommonGitDir(const std::filesystem::path& common) {
  std::error_code ec;
  const auto head_st = std::filesystem::symlink_status(common / "HEAD", ec);
  if (ec || !std::filesystem::is_regular_file(head_st)) return false;
  const auto obj_st = std::filesystem::symlink_status(common / "objects", ec);
  if (ec || !std::filesystem::is_directory(obj_st)) return false;
  const auto ref_st = std::filesystem::symlink_status(common / "refs", ec);
  if (ec || !std::filesystem::is_directory(ref_st)) return false;
  return true;
}

}  // namespace

std::optional<LinkedWorktreeInfo> detectLinkedWorktree(const std::filesystem::path& workspace_root) {
  std::error_code ec;
  const auto checkout = std::filesystem::canonical(workspace_root, ec);
  if (ec || !std::filesystem::is_directory(checkout, ec)) return std::nullopt;

  const auto dot_git_text = readPointerFile(checkout / ".git");
  if (!dot_git_text.has_value()) return std::nullopt;

  // 提取首条 "gitdir:" 指针行
  std::string target_raw;
  size_t pos = 0;
  while (pos < dot_git_text->size()) {
    const size_t eol = dot_git_text->find('\n', pos);
    const std::string_view line = (eol == std::string::npos)
                                      ? std::string_view(*dot_git_text).substr(pos)
                                      : std::string_view(*dot_git_text).substr(pos, eol - pos);
    if (line.starts_with("gitdir:")) {
      target_raw = trimAscii(line.substr(7));
      break;
    }
    if (eol == std::string::npos) break;
    pos = eol + 1;
  }
  if (target_raw.empty()) return std::nullopt;

  const auto admin = resolveExistingDir(checkout, target_raw);
  if (!admin.has_value()) return std::nullopt;
  if (admin->parent_path().filename() != "worktrees") return std::nullopt;

  const auto common = admin->parent_path().parent_path();
  const auto common_ptr = readPointerFile(*admin / "commondir");
  if (!common_ptr.has_value()) return std::nullopt;
  const auto resolved_common = resolveExistingDir(*admin, *common_ptr);
  if (!resolved_common.has_value() || !pathsEqual(*resolved_common, common)) return std::nullopt;

  const auto back_ptr = readPointerFile(*admin / "gitdir");
  if (!back_ptr.has_value()) return std::nullopt;
  const auto resolved_back = resolveCanonicalPath(*admin, *back_ptr);
  if (!resolved_back.has_value() || !pathsEqual(*resolved_back, checkout / ".git")) return std::nullopt;

  if (isWithinPath(common, checkout) || isWithinPath(checkout, common)) return std::nullopt;
  if (!isValidCommonGitDir(common)) return std::nullopt;

  return LinkedWorktreeInfo{common, *admin};
}

std::vector<std::filesystem::path> collectWorktreeSandboxWritableDirs(const LinkedWorktreeInfo& info) {
  std::vector<std::filesystem::path> dirs;
#if defined(_WIN32)
  // Windows 按子目录精准授权：涵盖 worktree 管理目录与对象/引用/日志目录，明确排除 hooks 防止恶意钩子逃逸
  std::error_code ec;
  dirs.push_back(info.admin_dir);
  for (const char* sub : {"objects", "refs", "logs"}) {
    const auto p = info.common_git_dir / sub;
    if (std::filesystem::is_directory(p, ec)) {
      dirs.push_back(p);
    }
  }
#else
  // Linux bwrap 挂载整个 common_git_dir 后再以 --ro-bind 锁定 hooks
  dirs.push_back(info.common_git_dir);
#endif
  return dirs;
}

}  // namespace dsh::exec
