#include "exec/world/local_world.h"
#include "exec/runtime/job_manager.h"
#include "exec/runtime/sandbox_runner.h"
#include "exec/runtime/shell_probe.h"

#include "base/crypto.h"
#include "base/utf.h"
#include "compat/locks.h"
#include "compat/paths.h"
#include "exec/world/file_search.h"
#include "exec/world/linked_worktree.h"
#include "exec/world/observed_files.h"

#include <algorithm>
#include <cctype>
#include <fstream>
#include <mutex>
#include <sstream>

namespace dsh::exec {

namespace {

constexpr size_t kMaxSingleLineDisplayBytes = 2000;

bool isWithinRoot(const std::filesystem::path& candidate, const std::filesystem::path& root) {
  auto c_it = candidate.begin();
  auto r_it = root.begin();
  for (; r_it != root.end(); ++r_it, ++c_it) {
    if (c_it == candidate.end()) return false;
#if defined(_WIN32)
    std::string cs = utf::wideToUtf8(c_it->wstring());
    std::string rs = utf::wideToUtf8(r_it->wstring());
    std::transform(cs.begin(), cs.end(), cs.begin(), [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
    std::transform(rs.begin(), rs.end(), rs.begin(), [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
    if (cs != rs) return false;
#else
    if (*c_it != *r_it) return false;
#endif
  }
  return true;
}

std::string normalizeLf(std::string_view src) {
  std::string out;
  out.reserve(src.size());
  for (size_t i = 0; i < src.size(); ++i) {
    if (src[i] == '\r' && i + 1 < src.size() && src[i + 1] == '\n') {
      continue;
    }
    out.push_back(src[i]);
  }
  return out;
}

std::string restoreCrlf(std::string_view lf_text) {
  std::string out;
  out.reserve(lf_text.size() + lf_text.size() / 16);
  for (char c : lf_text) {
    if (c == '\n') out.push_back('\r');
    out.push_back(c);
  }
  return out;
}

std::string buildCompactUnifiedDiff(std::string_view file_label,
                                    std::string_view before_lf,
                                    std::string_view after_lf) {
  std::ostringstream out;
  out << "--- a/" << file_label << "\n+++ b/" << file_label << "\n";
  auto splitLines = [](std::string_view s) {
    std::vector<std::string_view> lines;
    size_t pos = 0;
    while (pos < s.size()) {
      size_t end = s.find('\n', pos);
      if (end == std::string_view::npos) {
        lines.push_back(s.substr(pos));
        break;
      }
      lines.push_back(s.substr(pos, end - pos));
      pos = end + 1;
    }
    return lines;
  };
  const auto a = splitLines(before_lf);
  const auto b = splitLines(after_lf);
  size_t prefix = 0;
  while (prefix < a.size() && prefix < b.size() && a[prefix] == b[prefix]) ++prefix;
  size_t suffix = 0;
  while (suffix + prefix < a.size() && suffix + prefix < b.size() &&
         a[a.size() - 1 - suffix] == b[b.size() - 1 - suffix]) {
    ++suffix;
  }
  const size_t ctx_start = (prefix > 2) ? (prefix - 2) : 0;
  const size_t a_end = a.size() - suffix;
  const size_t b_end = b.size() - suffix;
  out << "@@ -" << (ctx_start + 1) << "," << (a_end - ctx_start)
      << " +" << (ctx_start + 1) << "," << (b_end - ctx_start) << " @@\n";
  for (size_t i = ctx_start; i < prefix; ++i) out << " " << a[i] << "\n";
  for (size_t i = prefix; i < a_end; ++i) out << "-" << a[i] << "\n";
  for (size_t i = prefix; i < b_end; ++i) out << "+" << b[i] << "\n";
  for (size_t i = 0; i < std::min<size_t>(2, suffix); ++i) out << " " << a[a_end + i] << "\n";
  return out.str();
}

}  // namespace

LocalWorld::LocalWorld(std::filesystem::path workspace_root, agent::SandboxMode mode)
    : mode_(mode) {
  std::error_code ec;
  root_ = std::filesystem::weakly_canonical(workspace_root, ec);
  if (ec || root_.empty()) root_ = workspace_root;
  // 检测链接 Git worktree：双向校验通过后为 workspace-write 沙箱开放共享 .git 目录（排除 hooks）
  if (auto wt = detectLinkedWorktree(root_); wt.has_value()) {
    worktree_writable_dirs_ = collectWorktreeSandboxWritableDirs(*wt);
    const auto hooks_dir = wt->common_git_dir / "hooks";
    if (std::filesystem::is_directory(hooks_dir, ec)) {
      worktree_readonly_subpaths_.push_back(hooks_dir);
    }
#if defined(_WIN32)
    for (const auto& wd : worktree_writable_dirs_) {
      acquireWinSandboxSharedDir(wd);
    }
#endif
  }
#if defined(_WIN32)
  const auto sys_tmp = std::filesystem::temp_directory_path(ec);
  if (!ec && !sys_tmp.empty()) {
    // 仅预分配隔离临时目录路径，首次启动受限子进程时按需建目录，避免只读会话产生空目录残留
    sandbox_temp_dir_ = sys_tmp / "dsh-sandbox-temp" / ("world-" + crypto::randomUuidV4());
  }
#endif
}

LocalWorld::~LocalWorld() {
#if defined(_WIN32)
  // 按进程内引用计数释放共享目录 ACL，避免同一主仓库下并发 worktree 相互剥离权限
  for (const auto& wd : worktree_writable_dirs_) {
    releaseWinSandboxSharedDir(wd);
  }
  if (!sandbox_temp_dir_.empty()) {
    cleanupWinSandboxTempDir(sandbox_temp_dir_);
  }
#endif
}

std::vector<std::string> LocalWorld::sandboxExtraWritableDirs() const {
  std::vector<std::string> out;
  std::vector<std::filesystem::path> extras;
  std::vector<std::filesystem::path> env_extras;
  {
    std::scoped_lock lk(extra_roots_mu_);
    extras = additional_writable_roots_;
    if (sandboxMode() == agent::SandboxMode::WorkspaceWrite) {
      env_extras = session_environment_writable_roots_;
    }
  }
  out.reserve(worktree_writable_dirs_.size() + extras.size() + env_extras.size());
  for (const auto& wd : worktree_writable_dirs_) out.push_back(utf::wideToUtf8(wd.wstring()));
  for (const auto& extra : extras) out.push_back(utf::wideToUtf8(extra.wstring()));
  for (const auto& extra : env_extras) out.push_back(utf::wideToUtf8(extra.wstring()));
  return out;
}

std::vector<std::string> LocalWorld::sandboxExtraReadonlySubpaths() const {
  std::vector<std::string> out;
  out.reserve(worktree_readonly_subpaths_.size());
  for (const auto& ro : worktree_readonly_subpaths_) out.push_back(utf::wideToUtf8(ro.wstring()));
  return out;
}

agent::ProcessRequest LocalWorld::enrichSandboxProcessRequest(const agent::ProcessRequest& req) const {
  agent::ProcessRequest effective = req;
  if (effective.sandbox_temp_dir.empty() && !sandbox_temp_dir_.empty()) {
    effective.sandbox_temp_dir = utf::wideToUtf8(sandbox_temp_dir_.wstring());
  }
  for (const auto& wd : worktree_writable_dirs_) {
    effective.extra_writable_dirs.push_back(utf::wideToUtf8(wd.wstring()));
  }
  {
    std::scoped_lock lk(extra_roots_mu_);
    for (const auto& extra : additional_writable_roots_) {
      effective.extra_writable_dirs.push_back(utf::wideToUtf8(extra.wstring()));
    }
    if (sandboxMode() == agent::SandboxMode::WorkspaceWrite) {
      for (const auto& extra : session_environment_writable_roots_) {
        effective.extra_writable_dirs.push_back(utf::wideToUtf8(extra.wstring()));
      }
    }
  }
  for (const auto& ro : worktree_readonly_subpaths_) {
    effective.extra_readonly_subpaths.push_back(utf::wideToUtf8(ro.wstring()));
  }
  return effective;
}

std::string LocalWorld::workspaceRoot() const {
  return utf::wideToUtf8(root_.wstring());
}

agent::WorldExecutionFacts LocalWorld::executionFacts() const {
  agent::WorldExecutionFacts f;
  const auto& sh = detectHostShellRuntime();
  f.shell_impl = std::string(wireShellImplName(sh.kind));
  f.shell_version = cachedHostShellVersion();
#if defined(_WIN32)
  if (sandboxMode() != agent::SandboxMode::DangerFullAccess) {
    f.sandbox_runner = "windows-acl";
    f.sandbox_enforcement = "partial";
  }
#endif
  // 非 Windows 本地沙箱仅为占位（受限模式由 sandbox_linux 明确返回 SANDBOX_UNAVAILABLE），不得宣称任何 runner。
  return f;
}

Result<std::filesystem::path> LocalWorld::resolveWorkspacePath(std::string_view raw_path, bool for_write) const {
  const agent::SandboxMode mode = sandboxMode();
  if (for_write && mode == agent::SandboxMode::ReadOnly) {
    return Error::make(ErrorDomain::Sandbox, "READ_ONLY_SANDBOX",
                       "[sandbox: file access denied under read-only mode] Write operation denied; "
                       "retry once with sandbox_permissions (\"workspace-write\" or \"danger-full-access\") + justification.");
  }

  std::filesystem::path p = raw_path.empty() ? root_ : std::filesystem::path(utf::utf8ToWide(raw_path));
  if (p.is_relative()) {
    p = root_ / p;
  }
  std::error_code ec;
  std::filesystem::path canon = std::filesystem::weakly_canonical(p, ec);
  if (ec) canon = p.lexically_normal();

  if (mode != agent::SandboxMode::DangerFullAccess && !isWithinRoot(canon, root_)) {
    bool allowed_extra = false;
    {
      std::scoped_lock lk(extra_roots_mu_);
      for (const auto& extra : additional_writable_roots_) {
        if (isWithinRoot(canon, extra)) {
          allowed_extra = true;
          break;
        }
      }
      if (!allowed_extra && mode == agent::SandboxMode::WorkspaceWrite) {
        for (const auto& extra : session_environment_writable_roots_) {
          if (isWithinRoot(canon, extra)) {
            allowed_extra = true;
            break;
          }
        }
      }
    }
    if (!allowed_extra && !for_write) {
      // 允许只读访问 $DSH_HOME 下的本机私有产物目录（spill / office-kit/outputs / tmp/shell-output / attachments/v1/files）
      auto normDir = [](const std::filesystem::path& dir) {
        std::error_code nec;
        auto c = std::filesystem::weakly_canonical(dir, nec);
        return (nec || c.empty()) ? dir.lexically_normal() : c;
      };
      const auto dsh_home = compat::resolveDshHome();
      const bool is_priv_read =
          isWithinRoot(canon, normDir(dsh_home / "spill")) ||
          isWithinRoot(canon, normDir(dsh_home / "office-kit" / "outputs")) ||
          isWithinRoot(canon, normDir(dsh_home / "tmp" / "shell-output")) ||
          isWithinRoot(canon, normDir(dsh_home / "attachments" / "v1" / "files"));
      if (is_priv_read) allowed_extra = true;
    }
    if (!allowed_extra) {
      return Error::make(ErrorDomain::Sandbox, "PATH_OUTSIDE_WORKSPACE",
                         "[sandbox: file access denied under " + std::string(agent::sandboxModeName(mode)) +
                             " mode] Path escapes workspace boundary: " + std::string(raw_path) +
                             " (retry once with sandbox_permissions=\"danger-full-access\" + justification if needed)");
    }
  }
  return canon;
}

std::optional<std::string> LocalWorld::processPathFromHostPath(std::string_view host_path) const {
  if (host_path.empty()) return std::nullopt;
  return std::string(host_path);
}

void LocalWorld::addWritableRoot(std::filesystem::path root_dir) {
  std::error_code ec;
  auto canon = std::filesystem::weakly_canonical(root_dir, ec);
  if (ec) canon = root_dir.lexically_normal();
  std::scoped_lock lk(extra_roots_mu_);
  if (std::find(additional_writable_roots_.begin(), additional_writable_roots_.end(), canon) ==
      additional_writable_roots_.end()) {
    additional_writable_roots_.push_back(std::move(canon));
  }
}

void LocalWorld::setAdditionalWritableRoots(const std::vector<std::string>& roots) {
  std::vector<std::filesystem::path> next;
  next.reserve(roots.size());
  for (const auto& root : roots) {
    std::error_code ec;
    auto canon = std::filesystem::weakly_canonical(std::filesystem::path(utf::utf8ToWide(root)), ec);
    if (ec || !std::filesystem::is_directory(canon, ec)) continue;
    if (std::find(next.begin(), next.end(), canon) == next.end()) next.push_back(std::move(canon));
  }
  std::scoped_lock lk(extra_roots_mu_);
  session_environment_writable_roots_ = std::move(next);
}

std::shared_ptr<LocalWorld> LocalWorld::cloneWithSandboxMode(agent::SandboxMode new_mode) const {
  auto cloned = std::make_shared<LocalWorld>(root_, new_mode);
  std::vector<std::filesystem::path> extras;
  std::vector<std::filesystem::path> env_extras;
  {
    std::scoped_lock lk(extra_roots_mu_);
    extras = additional_writable_roots_;
    env_extras = session_environment_writable_roots_;
  }
  for (auto& dir : extras) {
    cloned->addWritableRoot(std::move(dir));
  }
  // 即使克隆目标为只读/全权也保留候选；授权查询按新模式过滤，一次性提权到 WW 时可立即生效。
  cloned->session_environment_writable_roots_ = std::move(env_extras);
  return cloned;
}

std::shared_ptr<agent::IExecutionWorld> LocalWorld::resolveEscalated(
    const std::shared_ptr<agent::IExecutionWorld>& base,
    std::string_view sandbox_permissions) {
  if (!base || base->isRemote()) return base;
  const agent::SandboxMode cur = base->sandboxMode();
  agent::SandboxMode eff = cur;
  if (sandbox_permissions == "danger-full-access" || sandbox_permissions == "require_escalated") {
    eff = agent::SandboxMode::DangerFullAccess;
  } else if (sandbox_permissions == "workspace-write" && cur == agent::SandboxMode::ReadOnly) {
    eff = agent::SandboxMode::WorkspaceWrite;
  }
  if (eff == cur) return base;
  if (const auto* lw = dynamic_cast<const LocalWorld*>(base.get())) {
    return lw->cloneWithSandboxMode(eff);
  }
  return std::make_shared<LocalWorld>(std::filesystem::path(utf::utf8ToWide(base->workspaceRoot())), eff);
}

Result<std::string> LocalWorld::readBinaryFile(std::string_view raw_path, size_t max_bytes) {
  auto rp = resolveWorkspacePath(raw_path, false);
  if (!rp) return rp.error();
  const auto native = compat::toNativeLongPath(rp.value());
  std::error_code ec;
  const auto sz = std::filesystem::file_size(native, ec);
  if (ec) {
    return Error::make(ErrorDomain::Io, "FILE_NOT_FOUND",
                       "Cannot read binary file: " + std::string(raw_path));
  }
  if (sz > max_bytes) {
    return Error::make(ErrorDomain::Io, "FILE_TOO_LARGE",
                       "Binary file exceeds preview limit (" + std::to_string(sz) + " bytes)");
  }
  std::ifstream ifs(native, std::ios::binary);
  if (!ifs) {
    return Error::make(ErrorDomain::Io, "IO_READ_ERROR",
                       "Cannot open binary file: " + std::string(raw_path));
  }
  std::string out(static_cast<size_t>(sz), '\0');
  if (sz > 0 && !ifs.read(out.data(), static_cast<std::streamsize>(sz))) {
    return Error::make(ErrorDomain::Io, "IO_READ_ERROR",
                       "Failed reading binary bytes: " + std::string(raw_path));
  }
  return out;
}

Result<agent::WorldFileStamp> LocalWorld::statFile(std::string_view resolved_world_path) {
  std::filesystem::path p(utf::utf8ToWide(resolved_world_path));
  return ObservedFileTracker::captureLocalStamp(p);
}

Result<std::shared_ptr<agent::ManagedProcess>> LocalWorld::spawnProcess(const agent::ProcessRequest& req,
                                                                        std::stop_token stop) {
  const auto effective = enrichSandboxProcessRequest(req);
  return spawnSandboxedManagedProcess(effective, workspaceRoot(), sandboxMode(), stop);
}

Result<agent::FsReadResult> LocalWorld::readFile(const agent::FsReadRequest& req) {
  auto path_res = resolveWorkspacePath(req.path, false);
  if (!path_res) return path_res.error();

  const auto native_p = compat::toNativeLongPath(path_res.value());
  std::ifstream in(native_p, std::ios::binary);
  if (!in.is_open()) {
    return Error::make(ErrorDomain::Io, "FILE_NOT_FOUND", "Cannot open file: " + req.path);
  }

  std::error_code sz_ec;
  const uint64_t fsize = std::filesystem::file_size(native_p, sz_ec);
  const bool huge_file = (!sz_ec && fsize > 4u * 1024u * 1024u);

  agent::FsReadResult out;
  out.resolved_path = utf::wideToUtf8(path_res.value().wstring());
  std::string line;
  int line_no = 0;
  const int start = std::max(1, req.start_line);

  while (std::getline(in, line)) {
    ++line_no;
    if (!line.empty() && line.back() == '\r') line.pop_back();

    if (line_no < start) continue;
    if (req.end_line > 0 && line_no > req.end_line) {
      if (huge_file) {
        out.truncated = true;
        break;
      }
      continue;
    }

    // 对超长单行（如压缩 JS/JSON）安全截断单行长度，绝不整行跳过导致返回空串
    std::string display_line;
    const std::string_view effective_line = [&]() -> std::string_view {
      if (line.size() <= kMaxSingleLineDisplayBytes) return line;
      display_line = utf::capUtf8Prefix(line, kMaxSingleLineDisplayBytes);
      display_line.append(" ... [line truncated, ").append(std::to_string(line.size())).append(" bytes]");
      return display_line;
    }();

    const size_t sep = out.content.empty() ? 0 : 1;
    if (out.content.size() + sep + effective_line.size() > req.max_bytes) {
      if (out.content.empty()) {
        out.content = utf::capUtf8Prefix(effective_line, req.max_bytes);
      }
      out.truncated = true;
      if (huge_file) break;
      continue;
    }
    if (sep) out.content.push_back('\n');
    out.content.append(effective_line);
  }
  out.total_lines = line_no;
  ObservedFileTracker::shared().recordObservation(req.session_id, path_res.value());
  return out;
}

Result<std::string> LocalWorld::writeFile(const agent::FsWriteRequest& req) {
  auto path_res = resolveWorkspacePath(req.path, true);
  if (!path_res) return path_res.error();

  auto guard = ObservedFileTracker::shared().verifyForWrite(req.session_id, path_res.value());
  if (!guard) return guard.error();

  auto wr = compat::writeFileAtomic(path_res.value(), req.content, false);
  if (!wr) return wr.error();
  ObservedFileTracker::shared().recordObservation(req.session_id, path_res.value());
  return utf::wideToUtf8(path_res.value().wstring());
}

Result<agent::FsEditResult> LocalWorld::editFile(const agent::FsEditRequest& req) {
  if (req.target.empty()) {
    return Error::make(ErrorDomain::Tool, "EMPTY_TARGET", "edit target cannot be empty");
  }
  auto path_res = resolveWorkspacePath(req.path, true);
  if (!path_res) return path_res.error();

  auto guard = ObservedFileTracker::shared().verifyForEdit(req.session_id, path_res.value());
  if (!guard) return guard.error();

  const auto native_edit_path = compat::toNativeLongPath(path_res.value());
  std::error_code edit_sz_ec;
  const uint64_t edit_fsize = std::filesystem::file_size(native_edit_path, edit_sz_ec);
  if (!edit_sz_ec && edit_fsize > 32u * 1024u * 1024u) {
    return Error::make(ErrorDomain::Tool, "FILE_TOO_LARGE",
                       "Cannot edit file larger than 32 MiB in memory: " + req.path);
  }
  std::ifstream in(native_edit_path, std::ios::binary);
  if (!in.is_open()) {
    return Error::make(ErrorDomain::Io, "FILE_NOT_FOUND", "Cannot open file for edit: " + req.path);
  }
  std::ostringstream ss;
  ss << in.rdbuf();
  in.close();
  const std::string raw_before = ss.str();
  if (raw_before.find('\0') != std::string::npos) {
    return Error::make(ErrorDomain::Tool, "BINARY_FILE",
                       "Cannot edit binary file containing NUL bytes: " + req.path);
  }

  // 自动识别并保留原文件 CRLF / LF 换行符风格，统一在 LF 空间匹配以避免 Windows 多行编辑失配
  const bool had_crlf = (raw_before.find("\r\n") != std::string::npos);
  const std::string before_lf = had_crlf ? normalizeLf(raw_before) : raw_before;
  const std::string target_lf = normalizeLf(req.target);
  const std::string replacement_lf = normalizeLf(req.replacement);

  if (target_lf.empty()) {
    return Error::make(ErrorDomain::Tool, "EMPTY_TARGET", "edit target cannot be empty");
  }

  if (!req.replace_all) {
    const size_t first = before_lf.find(target_lf);
    if (first == std::string::npos) {
      return Error::make(ErrorDomain::Tool, "TARGET_NOT_FOUND", "Target text not found in " + req.path);
    }
    if (before_lf.find(target_lf, first + target_lf.size()) != std::string::npos) {
      return Error::make(ErrorDomain::Tool, "AMBIGUOUS_TARGET",
                         "Target text appears multiple times in " + req.path +
                             "; provide more surrounding context or set replace_all=true");
    }
  }

  std::string after_lf;
  int count = 0;
  size_t pos = 0;
  while (true) {
    const size_t found = before_lf.find(target_lf, pos);
    if (found == std::string::npos) {
      after_lf.append(before_lf.data() + pos, before_lf.size() - pos);
      break;
    }
    after_lf.append(before_lf.data() + pos, found - pos);
    after_lf.append(replacement_lf);
    pos = found + target_lf.size();
    ++count;
    if (!req.replace_all) {
      after_lf.append(before_lf.data() + pos, before_lf.size() - pos);
      break;
    }
  }

  if (count == 0) {
    return Error::make(ErrorDomain::Tool, "TARGET_NOT_FOUND", "Target text not found in " + req.path);
  }

  const std::string disk_after = had_crlf ? restoreCrlf(after_lf) : after_lf;
  auto wr = compat::writeFileAtomic(path_res.value(), disk_after, false);
  if (!wr) return wr.error();
  ObservedFileTracker::shared().recordObservation(req.session_id, path_res.value());

  agent::FsEditResult res;
  res.resolved_path = utf::wideToUtf8(path_res.value().wstring());
  res.replacements = count;
  res.unified_diff = buildCompactUnifiedDiff(req.path, before_lf, after_lf);
  res.old_normalized = target_lf;
  res.new_normalized = replacement_lf;
  res.before_text = before_lf;
  res.after_text = after_lf;
  return res;
}

Result<PatchApplySummary> LocalWorld::applyPatch(std::string_view patch_text, std::string_view session_id) {
  PatchPathResolver resolve_path = [this](std::string_view raw_path, bool for_write) {
    return resolveWorkspacePath(raw_path, for_write);
  };
  return applyMultiFilePatch(patch_text, session_id, resolve_path);
}

Result<std::vector<agent::DirEntry>> LocalWorld::listDir(std::string_view path) {
  auto path_res = resolveWorkspacePath(path, false);
  if (!path_res) return path_res.error();

  std::error_code ec;
  if (!std::filesystem::is_directory(path_res.value(), ec)) {
    return Error::make(ErrorDomain::Io, "NOT_A_DIRECTORY", "Path is not a directory");
  }

  std::vector<agent::DirEntry> entries;
  for (const auto& e : std::filesystem::directory_iterator(path_res.value(), ec)) {
    agent::DirEntry d;
    d.name = utf::wideToUtf8(e.path().filename().wstring());
    d.path = utf::wideToUtf8(e.path().wstring());
    d.is_dir = e.is_directory(ec);
    if (!d.is_dir) d.size_bytes = e.file_size(ec);
    entries.push_back(std::move(d));
  }
  std::sort(entries.begin(), entries.end(), [](const agent::DirEntry& a, const agent::DirEntry& b) {
    if (a.is_dir != b.is_dir) return a.is_dir > b.is_dir;
    return a.name < b.name;
  });
  return entries;
}

Result<std::vector<agent::SearchMatch>> LocalWorld::searchFiles(const agent::SearchRequest& req, std::stop_token stop) {
  auto base_res = resolveWorkspacePath(req.sub_path, false);
  if (!base_res) return base_res.error();
  return searchLocalFiles(root_, base_res.value(), req, stop);
}

Result<agent::ProcessResult> LocalWorld::runCommand(const agent::ProcessRequest& req, std::stop_token stop) {
  const auto effective = enrichSandboxProcessRequest(req);
  return runSandboxedCommand(effective, workspaceRoot(), sandboxMode(), stop);
}

Result<std::string> LocalWorld::gitDiff(std::string_view extra_args, std::stop_token stop) {
  for (char c : extra_args) {
    if (c == ';' || c == '&' || c == '|' || c == '`' || c == '$' || c == '\n' || c == '\r' ||
        c == '>' || c == '<' || c == '"' || c == '\'' || c == '(' || c == ')' || c == '%') {
      return Error::make(ErrorDomain::Sandbox, "UNSAFE_GIT_ARGS",
                         "Shell metacharacters are forbidden in git_diff args");
    }
  }

  {
    std::istringstream iss{std::string(extra_args)};
    std::string tok;
    while (iss >> tok) {
      // 仅拦截以 ~ 开头的家目录展开，放行 HEAD~1 等 git 修订语法
      if (tok.starts_with('~') ||
          tok == "--no-index" || tok == "--ext-diff" || tok == "--textconv" ||
          tok.starts_with("--output") || tok.starts_with("-O") ||
          tok.starts_with("--git-dir") || tok.starts_with("--work-tree") ||
          tok.starts_with("-c") || tok.starts_with("--exec")) {
        return Error::make(ErrorDomain::Sandbox, "UNSAFE_GIT_FLAG",
                           "Disallowed git flag in git_diff: " + tok);
      }
    }
  }

  agent::ProcessRequest pr;
  pr.command = extra_args.empty() ? "git --no-pager diff --no-ext-diff"
                                  : ("git --no-pager diff --no-ext-diff " + std::string(extra_args));
  pr.timeout_ms = 15'000;
  pr.allow_network = false;
  auto res = runCommand(pr, stop);
  if (!res) return res.error();
  if (res.value().exit_code != 0) {
    return Error::make(ErrorDomain::Tool, "GIT_DIFF_FAILED",
                       res.value().stderr_text.empty() ? "git diff exited non-zero" : res.value().stderr_text);
  }
  return res.value().stdout_text;
}

}  // namespace dsh::exec
