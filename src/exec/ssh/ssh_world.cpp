#include "exec/ssh/ssh_world.h"

#include "base/utf.h"
#include "exec/world/observed_files.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <sstream>

namespace dsh::exec::ssh {

namespace {

constexpr size_t kMaxSingleLineDisplayBytes = 2000;

std::string normalizeLf(std::string_view src) {
  std::string out;
  out.reserve(src.size());
  for (size_t i = 0; i < src.size(); ++i) {
    if (src[i] == '\r' && i + 1 < src.size() && src[i + 1] == '\n') continue;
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

std::string buildCompactDiff(std::string_view path_label,
                             std::string_view before_lf,
                             std::string_view after_lf) {
  std::ostringstream ss;
  ss << "--- a/" << path_label << "\n+++ b/" << path_label << "\n";
  size_t p1 = 0;
  size_t p2 = 0;
  int shown = 0;
  while ((p1 < before_lf.size() || p2 < after_lf.size()) && shown < 40) {
    const size_t n1 = before_lf.find('\n', p1);
    const size_t n2 = after_lf.find('\n', p2);
    const std::string_view l1 = p1 < before_lf.size()
                                    ? before_lf.substr(p1, n1 == std::string_view::npos ? std::string_view::npos : n1 - p1)
                                    : std::string_view{};
    const std::string_view l2 = p2 < after_lf.size()
                                    ? after_lf.substr(p2, n2 == std::string_view::npos ? std::string_view::npos : n2 - p2)
                                    : std::string_view{};
    if (l1 != l2) {
      if (p1 < before_lf.size()) ss << "-" << l1 << "\n";
      if (p2 < after_lf.size()) ss << "+" << l2 << "\n";
      ++shown;
    }
    p1 = (n1 == std::string_view::npos) ? before_lf.size() : (n1 + 1);
    p2 = (n2 == std::string_view::npos) ? after_lf.size() : (n2 + 1);
  }
  return ss.str();
}

}  // namespace

// SshWorld 的 SFTP 补丁后端：沿用统一的 ObservedFileTracker 远端键与 SshWorld 的 canonical 路径解析。
class SshPatchFileSystem final : public PatchFileSystem {
public:
  SshPatchFileSystem(SshWorld& world, std::shared_ptr<SshHostConnection> conn)
      : world_(world), conn_(std::move(conn)) {}

  Result<Target> resolve(std::string_view raw_path, bool for_write) override {
    auto canon = world_.resolveCanonicalRemotePath(conn_, raw_path, for_write);
    if (!canon) return canon.error();
    return Target{canon.value(), canon.value()};
  }
  Result<void> verifyForWrite(std::string_view session_id, const Target& target) override {
    if (session_id.empty()) return Result<void>::success();
    auto stamp = currentStamp(target);
    if (!stamp) return stamp.error();
    return ObservedFileTracker::shared().verifyWorldWrite(session_id, world_.worldId(), target.display, stamp.value());
  }
  Result<void> verifyForEdit(std::string_view session_id, const Target& target) override {
    if (session_id.empty()) return Result<void>::success();
    auto stamp = currentStamp(target);
    if (!stamp) return stamp.error();
    return ObservedFileTracker::shared().verifyWorldEdit(session_id, world_.worldId(), target.display, stamp.value());
  }
  Result<std::optional<std::string>> readFile(const Target& target) override {
    auto st_res = conn_->sftpStat(target.display, true);
    if (!st_res) return st_res.error();
    if (!st_res->exists || st_res->is_dir) return std::optional<std::string>{};
    if (st_res->size_bytes > kMaxPatchFileBytes) {
      return Error::make(ErrorDomain::Tool, "SSH_PATCH_FILE_TOO_LARGE",
                         "Remote file exceeds 16 MiB patch limit: " + target.display);
    }
    bool truncated = false;
    auto bytes_res = conn_->sftpReadBytes(target.display, kMaxPatchFileBytes, truncated);
    if (!bytes_res) return bytes_res.error();
    if (truncated) {
      return Error::make(ErrorDomain::Tool, "SSH_PATCH_FILE_TOO_LARGE",
                         "Remote file exceeds 16 MiB patch limit: " + target.display);
    }
    return std::optional<std::string>(std::move(bytes_res.value()));
  }
  Result<bool> exists(const Target& target) override {
    auto st_res = conn_->sftpStat(target.display, true);
    if (!st_res) return st_res.error();
    return st_res->exists;
  }
  Result<bool> sameFile(const Target& a, const Target& b) override {
    // SFTP stat 不提供硬链接 inode；canonical 路径相等就是同一文件，否则按不同文件处理（不覆盖已存在目标）。
    return a.display == b.display;
  }
  Result<void> writeAtomic(const Target& target, std::string_view content) override {
    auto st = conn_->sftpStat(target.display, true);
    const bool existed = st && st->exists && !st->is_dir;
    // 权限由 sftpUploadStream 统一保留；已存在文件不再隐性重建父目录。
    return conn_->sftpWriteAtomic(target.display, content, !existed);
  }
  Result<void> writeMovedAtomic(const Target& from, const Target& to, std::string_view content) override {
    auto st = conn_->sftpStat(from.display, true);
    const uint32_t mode = (st && st->exists) ? st->permissions : 0;
    auto wr = writeAtomic(to, content);
    if (!wr) return wr;
    if (mode != 0) return conn_->sftpSetPermissions(to.display, mode);
    return Result<void>::success();
  }
  Result<void> deleteFile(const Target& target) override {
    auto st_res = conn_->sftpStat(target.display, true);
    if (!st_res) return st_res.error();
    if (!st_res->exists) return Result<void>::success();
    return conn_->sftpRemoveFile(target.display);
  }
  Result<void> renameFile(const Target&, const Target&) override {
    // 远端 POSIX 大小写敏感，不存在本地 Windows 的仅改大小写自改名路径。
    return Error::make(ErrorDomain::Tool, "PATCH_RENAME_UNSUPPORTED", "Remote patch rename is not supported by this backend");
  }
  void recordObservation(std::string_view session_id, const Target& target) override {
    if (session_id.empty()) return;
    auto st_res = conn_->sftpStat(target.display, true);
    if (!st_res) return;
    std::optional<uint64_t> hash;
    if (st_res->exists && !st_res->is_dir && st_res->size_bytes <= kHashLimit) {
      bool truncated = false;
      auto bytes = conn_->sftpReadBytes(target.display, kHashLimit + 1, truncated);
      if (bytes && !truncated && bytes->size() <= kHashLimit) hash = SshWorld::computeFnv1a64(bytes.value());
    }
    ObservedFileTracker::shared().recordWorldObservation(
        session_id, world_.worldId(), target.display, SshWorld::makeStampFromRemoteStat(st_res.value(), hash));
  }

private:
  static constexpr size_t kHashLimit = 8u * 1024u * 1024u;
  static constexpr size_t kMaxPatchFileBytes = 16u * 1024u * 1024u;

  // 与 SshWorld::readFile/editFile 保存的指纹一致：<=8 MiB 的文件携带内容 hash，否则按 stat 大小/mtime。
  Result<agent::WorldFileStamp> currentStamp(const Target& target) {
    auto st_res = conn_->sftpStat(target.display, true);
    if (!st_res) return st_res.error();
    std::optional<uint64_t> hash;
    if (st_res->exists && !st_res->is_dir && st_res->size_bytes <= kHashLimit) {
      bool truncated = false;
      auto bytes = conn_->sftpReadBytes(target.display, kHashLimit + 1, truncated);
      if (bytes && !truncated && bytes->size() <= kHashLimit) hash = SshWorld::computeFnv1a64(bytes.value());
    }
    return SshWorld::makeStampFromRemoteStat(st_res.value(), hash);
  }

  SshWorld& world_;
  std::shared_ptr<SshHostConnection> conn_;
};

SshWorld::SshWorld(std::shared_ptr<SshSessionPool> pool,
                   std::string host_id,
                   std::string remote_workspace_root,
                   agent::SandboxMode mode,
                   agent::IUserInteractionGate* default_gate)
    : pool_(std::move(pool)),
      host_id_(std::move(host_id)),
      remote_root_(normalizeRemotePosixPath(remote_workspace_root, "/")),
      workspace_uri_(formatSshWorkspaceUri(host_id_, remote_root_)),
      mode_(mode),
      default_gate_(default_gate),
      cached_remote_home_(pool_ ? pool_->cachedRemoteHome(host_id_) : std::string{}) {}

std::shared_ptr<agent::IExecutionWorld> SshWorld::cloneForSandboxMode(agent::SandboxMode new_mode) const {
  auto cloned = std::make_shared<SshWorld>(pool_, host_id_, remote_root_, new_mode, default_gate_);
  {
    std::scoped_lock lk(home_mu_);
    cloned->cached_remote_home_ = cached_remote_home_;
  }
  cloned->bwrap_probe_state_.store(bwrap_probe_state_.load(std::memory_order_acquire),
                                    std::memory_order_release);
  return cloned;
}

uint64_t SshWorld::computeFnv1a64(std::string_view bytes) noexcept {
  uint64_t h = 14695981039346656037ull;
  for (unsigned char b : bytes) {
    h ^= static_cast<uint64_t>(b);
    h *= 1099511628211ull;
  }
  return h;
}

agent::WorldFileStamp SshWorld::makeStampFromRemoteStat(const SshRemoteStat& st,
                                                        std::optional<uint64_t> fnv_hash) {
  agent::WorldFileStamp out;
  out.exists = st.exists;
  out.is_dir = st.is_dir;
  out.size_bytes = st.size_bytes;
  out.mtime_ticks = st.mtime_sec;
  if (fnv_hash.has_value()) {
    out.content_hash = *fnv_hash;
    out.has_hash = true;
  }
  return out;
}

Result<std::shared_ptr<SshHostConnection>> SshWorld::connect(std::stop_token stop) const {
  if (!pool_) {
    return Error::make(ErrorDomain::Network, "SSH_POOL_MISSING", "SSH session pool is not initialized");
  }
  auto res = pool_->acquire(host_id_, default_gate_, stop);
  if (res && res.value()) {
    std::scoped_lock lk(home_mu_);
    cached_remote_home_ = res.value()->remoteHomeDir();
  }
  return res;
}

Result<std::shared_ptr<SshHostConnection>> SshWorld::connectWorkspaceFiles(std::stop_token stop) const {
  return connect(stop);
}

Result<std::filesystem::path> SshWorld::resolveWorkspacePath(std::string_view raw_path,
                                                             bool for_write) const {
  auto rp = resolveWorldPath(raw_path, for_write);
  if (!rp) return rp.error();
  return std::filesystem::path(utf::utf8ToWide(*rp));
}

Result<std::string> SshWorld::resolveWorldPath(std::string_view raw_path, bool for_write) const {
  if (for_write && sandboxMode() == agent::SandboxMode::ReadOnly) {
    return Error::make(ErrorDomain::Sandbox, "READ_ONLY_SANDBOX",
                       "Write operation denied under read-only sandbox preset");
  }
  std::string stripped(raw_path);
  if (auto uri = parseSshWorkspaceUri(stripped); uri.has_value() && uri->host_id == host_id_) {
    stripped = uri->remote_path;
  }

  std::string home;
  {
    std::scoped_lock lk(home_mu_);
    home = cached_remote_home_;
  }
  if (home.empty() && pool_) {
    home = pool_->cachedRemoteHome(host_id_);
    if (!home.empty()) {
      std::scoped_lock lk(home_mu_);
      cached_remote_home_ = home;
    }
  }

  auto expandWithHome = [&](std::string_view p) -> std::string {
    if (home.empty()) return std::string(p);
    if (p == "~") return normalizeRemotePosixPath(home, "/");
    if (p.starts_with("~/")) return normalizeRemotePosixPath(p.substr(2), home);
    return std::string(p);
  };

  const std::string eff_root = expandWithHome(remote_root_);
  const std::string eff_raw = expandWithHome(stripped);
  const std::string lex_norm = normalizeRemotePosixPath(eff_raw, eff_root);
  if (sandboxMode() != agent::SandboxMode::DangerFullAccess &&
      !isRemotePosixSubpath(lex_norm, eff_root)) {
    return Error::make(ErrorDomain::Sandbox, "PATH_OUTSIDE_WORKSPACE",
                       "Remote path escapes workspace boundary (" + eff_root + "): " +
                           std::string(raw_path));
  }
  return lex_norm;
}

Result<std::string> SshWorld::resolveCanonicalRemotePath(
    const std::shared_ptr<SshHostConnection>& conn,
    std::string_view raw_path,
    bool for_write) const {
  if (for_write && sandboxMode() == agent::SandboxMode::ReadOnly) {
    return Error::make(ErrorDomain::Sandbox, "READ_ONLY_SANDBOX",
                       "Write operation denied under read-only sandbox preset");
  }

  std::string stripped(raw_path);
  if (auto uri = parseSshWorkspaceUri(stripped); uri.has_value() && uri->host_id == host_id_) {
    stripped = uri->remote_path;
  }

  const std::string& home = conn->remoteHomeDir();
  auto expandWithConnHome = [&](std::string_view p) -> std::string {
    if (p == "~") return normalizeRemotePosixPath(home, "/");
    if (p.starts_with("~/")) return normalizeRemotePosixPath(p.substr(2), home);
    return std::string(p);
  };

  const std::string root_expanded = expandWithConnHome(remote_root_);
  const std::string eff_raw = expandWithConnHome(stripped);
  const std::string target = normalizeRemotePosixPath(eff_raw, root_expanded);
  if (sandboxMode() != agent::SandboxMode::DangerFullAccess &&
      !isRemotePosixSubpath(target, root_expanded)) {
    return Error::make(ErrorDomain::Sandbox, "PATH_OUTSIDE_WORKSPACE",
                       "Remote path escapes workspace boundary (" + root_expanded + "): " +
                           std::string(raw_path));
  }

  std::string canon_root = root_expanded;
  if (auto rr = conn->sftpRealpath(root_expanded); rr) {
    canon_root = rr.value();
  } else if (sandboxMode() != agent::SandboxMode::DangerFullAccess) {
    return Error::make(ErrorDomain::Sandbox, "SSH_SFTP_REALPATH_FAILED",
                       "Cannot canonicalize remote workspace root: " + root_expanded);
  }

  std::string canon_target;
  if (auto rt = conn->sftpRealpath(target); rt) {
    canon_target = rt.value();
  } else {
    // 文件或多级父目录尚不存在：逐级校验不存在悬空符号链接，并向上回溯至最近真实祖先目录
    std::string cur = target;
    std::vector<std::string> suffix_parts;
    bool resolved_ancestor = false;
    for (int depth = 0; depth < 128; ++depth) {
      const auto lst = conn->sftpStat(cur, false);
      if (!lst) {
        return Error::make(ErrorDomain::Sandbox, "SSH_DANGLING_SYMLINK",
                           "Refusing to traverse unresolved or dangling remote symlink: " + cur);
      }
      if (lst->exists && lst->is_symlink) {
        // 已存在的符号链接祖先（如工作区根 current -> /srv/app）先 realpath 再拼接待创建后缀；
        // 只有无法解析的悬空链接才拒绝。
        if (auto rp = conn->sftpRealpath(cur); rp) {
          canon_target = rp.value();
          for (auto it = suffix_parts.rbegin(); it != suffix_parts.rend(); ++it) {
            if (canon_target != "/") canon_target.push_back('/');
            canon_target.append(*it);
          }
          resolved_ancestor = true;
          break;
        }
        return Error::make(ErrorDomain::Sandbox, "SSH_DANGLING_SYMLINK",
                           "Refusing to traverse unresolved or dangling remote symlink: " + cur);
      }
      const size_t slash = cur.rfind('/');
      const std::string leaf = (slash == std::string::npos) ? cur : cur.substr(slash + 1);
      if (!leaf.empty()) suffix_parts.push_back(leaf);
      cur = (slash == 0 || slash == std::string::npos) ? "/" : cur.substr(0, slash);
      if (auto rp = conn->sftpRealpath(cur); rp) {
        canon_target = rp.value();
        for (auto it = suffix_parts.rbegin(); it != suffix_parts.rend(); ++it) {
          if (canon_target != "/") canon_target.push_back('/');
          canon_target.append(*it);
        }
        resolved_ancestor = true;
        break;
      }
      if (cur == "/") break;
    }
    if (!resolved_ancestor) {
      return Error::make(ErrorDomain::Io, "SSH_SFTP_REALPATH_FAILED",
                         "Cannot resolve remote ancestor path for: " + target);
    }
  }

  if (sandboxMode() != agent::SandboxMode::DangerFullAccess &&
      !isRemotePosixSubpath(canon_target, canon_root)) {
    return Error::make(ErrorDomain::Sandbox, "PATH_OUTSIDE_WORKSPACE",
                       "Remote symlink target escapes workspace root '" + canon_root + "': " + canon_target);
  }
  return canon_target;
}

Result<agent::WorldFileStamp> SshWorld::statFile(std::string_view resolved_world_path) {
  auto conn = connect();
  if (!conn) return conn.error();
  auto st = conn.value()->sftpStat(resolved_world_path, true);
  if (!st) return st.error();
  return makeStampFromRemoteStat(*st);
}

Result<std::string> SshWorld::readBinaryFile(std::string_view raw_path, size_t max_bytes) {
  auto conn_res = connect();
  if (!conn_res) return conn_res.error();
  const auto& conn = conn_res.value();

  auto canon_res = resolveCanonicalRemotePath(conn, raw_path, false);
  if (!canon_res) return canon_res.error();
  const std::string& canon = canon_res.value();

  auto st_res = conn->sftpStat(canon, true);
  if (!st_res) return st_res.error();
  if (!st_res->exists || st_res->is_dir) {
    return Error::make(ErrorDomain::Io, "FILE_NOT_FOUND", "Remote file not found: " + canon);
  }
  if (st_res->size_bytes > max_bytes) {
    return Error::make(ErrorDomain::Io, "FILE_TOO_LARGE",
                       "Remote binary file exceeds preview limit (" +
                           std::to_string(st_res->size_bytes) + " bytes)");
  }
  bool truncated = false;
  auto bytes = conn->sftpReadBytes(canon, max_bytes, truncated);
  if (!bytes) return bytes.error();
  if (truncated) {
    return Error::make(ErrorDomain::Io, "FILE_TOO_LARGE", "Remote binary file truncated at limit");
  }
  return bytes;
}

Result<agent::FsReadResult> SshWorld::readFile(const agent::FsReadRequest& req) {
  auto conn_res = connect();
  if (!conn_res) return conn_res.error();
  const auto& conn = conn_res.value();

  auto canon_res = resolveCanonicalRemotePath(conn, req.path, false);
  if (!canon_res) return canon_res.error();
  const std::string& canon = canon_res.value();

  auto st_res = conn->sftpStat(canon, true);
  if (!st_res) return st_res.error();
  if (!st_res->exists || st_res->is_dir) {
    return Error::make(ErrorDomain::Io, "FILE_NOT_FOUND", "Remote file not found: " + canon);
  }

  bool raw_truncated = false;
  const size_t fetch_cap = std::max<size_t>(req.max_bytes * 4, 8u * 1024u * 1024u);
  auto raw_res = conn->sftpReadBytes(canon, fetch_cap, raw_truncated);
  if (!raw_res) return raw_res.error();
  const std::string& full_raw = raw_res.value();

  if (!req.session_id.empty()) {
    std::optional<uint64_t> hash;
    if (!raw_truncated) {
      hash = computeFnv1a64(full_raw);
    }
    ObservedFileTracker::shared().recordWorldObservation(
        req.session_id, worldId(), canon, makeStampFromRemoteStat(*st_res, hash));
  }

  agent::FsReadResult out;
  out.resolved_path = canon;
  const int start = std::max(1, req.start_line);
  int line_no = 0;
  size_t pos = 0;

  if (!full_raw.empty()) {
    while (pos <= full_raw.size()) {
      if (pos == full_raw.size() && full_raw.back() == '\n') break;
      const size_t nl = full_raw.find('\n', pos);
      const bool last = (nl == std::string::npos);
      std::string_view line = last ? std::string_view(full_raw).substr(pos)
                                   : std::string_view(full_raw).substr(pos, nl - pos);
      if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
      ++line_no;

      if (line_no >= start && (req.end_line <= 0 || line_no <= req.end_line)) {
        std::string capped_line;
        const std::string_view eff = [&]() -> std::string_view {
          if (line.size() <= kMaxSingleLineDisplayBytes) return line;
          capped_line = utf::capUtf8Prefix(line, kMaxSingleLineDisplayBytes);
          capped_line.append(" ... [line truncated]");
          return capped_line;
        }();
        const size_t sep = out.content.empty() ? 0 : 1;
        if (out.content.size() + sep + eff.size() <= req.max_bytes) {
          if (sep > 0) out.content.push_back('\n');
          out.content.append(eff);
        } else {
          out.truncated = true;
        }
      }

      if (last) break;
      pos = nl + 1;
    }
  }

  out.total_lines = line_no;
  if (raw_truncated) out.truncated = true;
  return out;
}

Result<std::string> SshWorld::writeFile(const agent::FsWriteRequest& req) {
  auto conn_res = connect();
  if (!conn_res) return conn_res.error();
  const auto& conn = conn_res.value();

  auto canon_res = resolveCanonicalRemotePath(conn, req.path, true);
  if (!canon_res) return canon_res.error();
  const std::string& canon = canon_res.value();

  if (!req.session_id.empty()) {
    auto cur_stat = conn->sftpStat(canon, true);
    if (!cur_stat) return cur_stat.error();
    std::optional<uint64_t> hash;
    if (cur_stat->exists && !cur_stat->is_dir && cur_stat->size_bytes <= 8u * 1024u * 1024u) {
      bool trunc = false;
      if (auto cur_bytes = conn->sftpReadBytes(canon, 8u * 1024u * 1024u + 1, trunc);
          cur_bytes && !trunc) {
        hash = computeFnv1a64(*cur_bytes);
      }
    }
    auto vw = ObservedFileTracker::shared().verifyWorldWrite(
        req.session_id, worldId(), canon, makeStampFromRemoteStat(*cur_stat, hash));
    if (!vw) return vw.error();
  }

  if (auto wr = conn->sftpWriteAtomic(canon, req.content, req.create_dirs); !wr) {
    return wr.error();
  }

  if (!req.session_id.empty()) {
    if (auto post_stat = conn->sftpStat(canon, true); post_stat) {
      std::optional<uint64_t> hash;
      if (req.content.size() <= 8u * 1024u * 1024u) {
        hash = computeFnv1a64(req.content);
      }
      ObservedFileTracker::shared().recordWorldObservation(
          req.session_id, worldId(), canon, makeStampFromRemoteStat(*post_stat, hash));
    }
  }
  return canon;
}

Result<agent::FsEditResult> SshWorld::editFile(const agent::FsEditRequest& req) {
  if (req.target.empty()) {
    return Error::make(ErrorDomain::Format, "EMPTY_EDIT_TARGET", "Edit target must not be empty");
  }
  auto conn_res = connect();
  if (!conn_res) return conn_res.error();
  const auto& conn = conn_res.value();

  auto canon_res = resolveCanonicalRemotePath(conn, req.path, true);
  if (!canon_res) return canon_res.error();
  const std::string& canon = canon_res.value();

  auto cur_stat = conn->sftpStat(canon, true);
  if (!cur_stat) return cur_stat.error();
  if (!cur_stat->exists || cur_stat->is_dir) {
    return Error::make(ErrorDomain::Io, "FILE_NOT_FOUND", "Remote file not found: " + canon);
  }

  bool trunc = false;
  auto raw_res = conn->sftpReadBytes(canon, 16u * 1024u * 1024u, trunc);
  if (!raw_res) return raw_res.error();
  if (trunc) {
    return Error::make(ErrorDomain::Tool, "SSH_EDIT_FILE_TOO_LARGE",
                       "Remote file exceeds 16 MiB in-memory edit limit: " + canon);
  }
  const std::string& original = raw_res.value();

  if (!req.session_id.empty()) {
    std::optional<uint64_t> hash;
    if (original.size() <= 8u * 1024u * 1024u) hash = computeFnv1a64(original);
    auto ve = ObservedFileTracker::shared().verifyWorldEdit(
        req.session_id, worldId(), canon, makeStampFromRemoteStat(*cur_stat, hash));
    if (!ve) return ve.error();
  }

  const bool had_crlf = original.find("\r\n") != std::string::npos;
  const std::string src_lf = normalizeLf(original);
  const std::string tgt_lf = normalizeLf(req.target);
  const std::string rep_lf = normalizeLf(req.replacement);

  const size_t first = src_lf.find(tgt_lf);
  if (first == std::string::npos) {
    return Error::make(ErrorDomain::Tool, "EDIT_TARGET_NOT_FOUND",
                       "old_string was not found in remote file: " + canon);
  }
  if (!req.replace_all && src_lf.find(tgt_lf, first + tgt_lf.size()) != std::string::npos) {
    return Error::make(ErrorDomain::Tool, "EDIT_TARGET_AMBIGUOUS",
                       "old_string matched multiple locations in remote file; set replace_all=true or add context");
  }

  std::string updated_lf;
  int count = 0;
  if (!req.replace_all) {
    updated_lf = src_lf.substr(0, first) + rep_lf + src_lf.substr(first + tgt_lf.size());
    count = 1;
  } else {
    size_t pos = 0;
    while (pos <= src_lf.size()) {
      const size_t hit = src_lf.find(tgt_lf, pos);
      if (hit == std::string::npos) {
        updated_lf.append(src_lf.substr(pos));
        break;
      }
      updated_lf.append(src_lf.substr(pos, hit - pos));
      updated_lf.append(rep_lf);
      pos = hit + tgt_lf.size();
      ++count;
    }
  }

  const std::string final_bytes = had_crlf ? restoreCrlf(updated_lf) : updated_lf;
  if (auto wr = conn->sftpWriteAtomic(canon, final_bytes, false); !wr) {
    return wr.error();
  }

  if (!req.session_id.empty()) {
    if (auto post_stat = conn->sftpStat(canon, true); post_stat) {
      std::optional<uint64_t> hash;
      if (final_bytes.size() <= 8u * 1024u * 1024u) hash = computeFnv1a64(final_bytes);
      ObservedFileTracker::shared().recordWorldObservation(
          req.session_id, worldId(), canon, makeStampFromRemoteStat(*post_stat, hash));
    }
  }

  agent::FsEditResult out;
  out.resolved_path = canon;
  out.replacements = count;
  out.unified_diff = buildCompactDiff(canon, src_lf, updated_lf);
  out.old_normalized = src_lf;
  out.new_normalized = updated_lf;
  out.before_text = src_lf;
  out.after_text = updated_lf;
  return out;
}

Result<PatchApplySummary> SshWorld::applyPatch(std::string_view patch_text, std::string_view session_id) {
  auto conn_res = connect();
  if (!conn_res) return conn_res.error();
  SshPatchFileSystem file_system(*this, conn_res.value());
  return applyMultiFilePatch(patch_text, session_id, file_system);
}

Result<std::vector<agent::DirEntry>> SshWorld::listDir(std::string_view path) {
  auto conn_res = connect();
  if (!conn_res) return conn_res.error();
  auto canon = resolveCanonicalRemotePath(conn_res.value(), path, false);
  if (!canon) return canon.error();
  return conn_res.value()->sftpListDir(*canon);
}

Result<std::vector<agent::SearchMatch>> SshWorld::searchFiles(const agent::SearchRequest& req,
                                                              std::stop_token stop) {
  auto conn_res = connect(stop);
  if (!conn_res) return conn_res.error();
  auto search_dir = resolveCanonicalRemotePath(conn_res.value(), req.sub_path, false);
  if (!search_dir) return search_dir.error();

  std::string run_cwd = *search_dir;
  std::string target_arg = ".";
  if (!req.is_glob) {
    if (auto st = conn_res.value()->sftpStat(*search_dir, true); st && st->exists && !st->is_dir) {
      const size_t slash = search_dir->rfind('/');
      if (slash == std::string::npos) {
        run_cwd = "/";
        target_arg = *search_dir;
      } else {
        run_cwd = (slash == 0) ? "/" : search_dir->substr(0, slash);
        target_arg = search_dir->substr(slash + 1);
      }
    }
  }

  const size_t cap = std::clamp<size_t>(req.max_results, 1, 1000);
  std::string cmd;
  if (req.is_glob) {
    cmd = "if command -v rg >/dev/null 2>&1; then rg --files -g " +
          shellQuotePosixSingle(req.pattern) + " . | head -n " + std::to_string(cap) +
          "; else find . \\( -type f -o -type l \\) -name " + shellQuotePosixSingle(req.pattern) +
          " | head -n " + std::to_string(cap) + "; fi";
  } else {
    std::string rg_flags = req.case_sensitive ? "--json -n " : "--json -n -i ";
    if (!req.use_regex) rg_flags += "-F ";
    if (!req.file_glob.empty()) rg_flags += "-g " + shellQuotePosixSingle(req.file_glob) + " ";
    std::string grep_flags = req.case_sensitive ? "-rnHI " : "-rnHIi ";
    if (!req.use_regex) grep_flags += "-F ";
    cmd = "if command -v rg >/dev/null 2>&1; then rg " + rg_flags + "-- " +
          shellQuotePosixSingle(req.pattern) + " " + shellQuotePosixSingle(target_arg) +
          "; else grep " + grep_flags + "-- " + shellQuotePosixSingle(req.pattern) + " " +
          shellQuotePosixSingle(target_arg) + "; fi";
  }

  agent::ProcessRequest preq;
  preq.command = std::move(cmd);
  preq.cwd = run_cwd;
  preq.timeout_ms = 30'000;
  auto pres = runCommand(preq, stop);
  if (!pres) return pres.error();

  std::vector<agent::SearchMatch> matches;
  std::istringstream iss(pres->stdout_text);
  std::string line;
  while (std::getline(iss, line) && matches.size() < cap) {
    if (!line.empty() && line.back() == '\r') line.pop_back();
    if (line.empty()) continue;
    if (req.is_glob) {
      std::string rel = line.starts_with("./") ? line.substr(2) : line;
      matches.push_back(agent::SearchMatch{
          (run_cwd == "/" ? "/" : (run_cwd + "/")) + rel, 0, {}});
      continue;
    }
    if (line.front() == '{') {
      auto j = nlohmann::json::parse(line, nullptr, false);
      if (!j.is_discarded() && j.value("type", "") == "match" && j.contains("data")) {
        const auto& d = j["data"];
        std::string p = d.contains("path") ? d["path"].value("text", "") : "";
        if (p.starts_with("./")) p.erase(0, 2);
        const int ln = d.value("line_number", 0);
        std::string snip = d.contains("lines") ? d["lines"].value("text", "") : "";
        while (!snip.empty() && (snip.back() == '\n' || snip.back() == '\r')) snip.pop_back();
        matches.push_back(agent::SearchMatch{
            (run_cwd == "/" ? "/" : (run_cwd + "/")) + p, ln, std::move(snip)});
      }
      continue;
    }
    // POSIX grep -rnHI 行格式：file:line:snippet
    const size_t c1 = line.find(':');
    const size_t c2 = (c1 == std::string::npos) ? std::string::npos : line.find(':', c1 + 1);
    if (c1 != std::string::npos && c2 != std::string::npos) {
      std::string p = line.substr(0, c1);
      if (p.starts_with("./")) p.erase(0, 2);
      const int ln = std::atoi(line.substr(c1 + 1, c2 - c1 - 1).c_str());
      matches.push_back(agent::SearchMatch{
          (run_cwd == "/" ? "/" : (run_cwd + "/")) + p, ln, line.substr(c2 + 1)});
    }
  }
  return matches;
}

bool SshWorld::probeRemoteBwrap(const std::shared_ptr<SshHostConnection>& conn,
                                std::stop_token stop) const {
  const int st = bwrap_probe_state_.load(std::memory_order_acquire);
  if (st != 0) return st > 0;
  // 按运行时完全一致的标志探活（含 --dev/--unshare-pid/--proc/--die-with-parent/--tmpfs），超时不永久写死失败
  auto proc = conn->spawnExecProcess(
      "command -v bwrap >/dev/null 2>&1 && bwrap --ro-bind / / --dev /dev --unshare-pid --proc /proc "
      "--die-with-parent --tmpfs /tmp -- /bin/sh -c true 2>/dev/null",
      "/");
  bool available = false;
  bool definitive = false;
  if (proc && proc.value()) {
    if (proc.value()->waitForExit(3'000, stop)) {
      definitive = true;
      available = (proc.value()->exitCode() == 0);
    } else {
      proc.value()->terminateTree();
    }
  }
  if (definitive) {
    bwrap_probe_state_.store(available ? 1 : -1, std::memory_order_release);
  }
  return available;
}

Result<std::string> SshWorld::wrapRemoteSandboxCommand(const std::shared_ptr<SshHostConnection>& conn,
                                                       std::string_view raw_cmd,
                                                       std::string_view canon_cwd,
                                                       std::stop_token stop) const {
  const agent::SandboxMode mode = sandboxMode();
  if (mode == agent::SandboxMode::DangerFullAccess) return std::string(raw_cmd);
  // 远端缺少可用 bwrap 时明确拒绝，绝不静默降级为裸命令（fail-closed）。
  if (!probeRemoteBwrap(conn, stop)) {
    return Error::make(ErrorDomain::Sandbox, "SANDBOX_UNAVAILABLE",
                       "sandbox mode \"" + std::string(agent::sandboxModeName(mode)) +
                           "\" is requested but no sandbox backend is usable on SSH host '" + host_id_ +
                           "'; refusing to run the command unconfined.");
  }
  // 只读根 + 私有 /dev、/proc、PID 命名空间；仅 workspace-write 追加可写 /tmp 与工作区绑定。
  std::string cmd = "bwrap --ro-bind / / --dev /dev --unshare-pid --proc /proc --die-with-parent";
  if (mode == agent::SandboxMode::WorkspaceWrite) {
    auto root_res = resolveCanonicalRemotePath(conn, remote_root_, false);
    const std::string root_dir = root_res ? root_res.value() : remote_root_;
    cmd += " --tmpfs /tmp --bind " + shellQuotePosixSingle(root_dir) + " " + shellQuotePosixSingle(root_dir);
  }
  cmd += " --chdir " + shellQuotePosixSingle(canon_cwd) + " -- /bin/sh -lc " + shellQuotePosixSingle(raw_cmd);
  return cmd;
}

Result<std::shared_ptr<agent::ManagedProcess>> SshWorld::spawnProcess(const agent::ProcessRequest& req,
                                                                      std::stop_token stop) {
  auto conn_res = connect(stop);
  if (!conn_res) return conn_res.error();
  const auto& conn = conn_res.value();
  auto cwd_res = resolveCanonicalRemotePath(conn, req.cwd.empty() ? remote_root_ : req.cwd, false);
  if (!cwd_res) return cwd_res.error();
  auto wrapped = wrapRemoteSandboxCommand(conn, req.command, *cwd_res, stop);
  if (!wrapped) return wrapped.error();
  return conn->spawnExecProcess(wrapped.value(), *cwd_res);
}

Result<agent::ProcessResult> SshWorld::runTrustedRemoteCommand(const agent::ProcessRequest& req,
                                                               std::stop_token stop) {
  auto conn_res = connect(stop);
  if (!conn_res) return conn_res.error();
  const auto& conn = conn_res.value();
  auto cwd_res = resolveCanonicalRemotePath(
      conn, req.cwd.empty() ? remote_root_ : req.cwd, false);
  if (!cwd_res) return cwd_res.error();

  auto proc_res = conn->spawnExecProcess(req.command, *cwd_res);
  if (!proc_res) return proc_res.error();
  const auto& proc = proc_res.value();

  agent::ProcessResult out;
  const bool finished = proc->waitForExit(req.timeout_ms, stop);
  if (!finished) {
    proc->terminateTree();
    (void)proc->waitForExit(1500, {});
    out.cancelled = stop.stop_requested();
    out.timed_out = !out.cancelled;
  }
  out.exit_code = proc->exitCode();
  out.stdout_text = proc->stdoutBuffer().readAll();
  out.stderr_text = proc->stderrBuffer().readAll();
  if (out.stdout_text.size() > req.max_output_bytes) {
    out.stdout_text = utf::capUtf8Prefix(out.stdout_text, req.max_output_bytes);
  }
  if (out.stderr_text.size() > req.max_output_bytes) {
    out.stderr_text = utf::capUtf8Prefix(out.stderr_text, req.max_output_bytes);
  }
  return out;
}

Result<agent::ProcessResult> SshWorld::runCommand(const agent::ProcessRequest& req,
                                                  std::stop_token stop) {
  auto conn_res = connect(stop);
  if (!conn_res) return conn_res.error();
  const agent::SandboxMode mode = sandboxMode();
  if (mode == agent::SandboxMode::DangerFullAccess) return runTrustedRemoteCommand(req, stop);
  // read-only 与 workspace-write 同样经远端沙箱包裹：不再有“三条只读白名单”或 raw 回退。
  auto cwd_res = resolveCanonicalRemotePath(conn_res.value(), req.cwd.empty() ? remote_root_ : req.cwd, false);
  if (!cwd_res) return cwd_res.error();
  auto wrapped = wrapRemoteSandboxCommand(conn_res.value(), req.command, *cwd_res, stop);
  if (!wrapped) return wrapped.error();
  agent::ProcessRequest confined = req;
  confined.command = wrapped.value();
  return runTrustedRemoteCommand(confined, stop);
}

Result<std::string> SshWorld::gitDiff(std::string_view extra_args, std::stop_token stop) {
  for (char c : extra_args) {
    if (c == ';' || c == '&' || c == '|' || c == '`' || c == '$' || c == '\n' || c == '\r' ||
        c == '>' || c == '<' || c == '"' || c == '\'' || c == '(' || c == ')' || c == '%' ||
        c == '\\' || c == '*' || c == '?' || c == '[' || c == ']' || c == '{' || c == '}') {
      return Error::make(ErrorDomain::Sandbox, "UNSAFE_GIT_ARGS",
                         "Shell metacharacters are forbidden in git_diff args");
    }
  }
  // 只读 bwrap 下根文件系统不可写：禁用 optional locks，避免 git diff 刷新索引时尝试创建 .git/index.lock 失败。
  std::string cmd = "GIT_OPTIONAL_LOCKS=0 git --no-pager diff --no-ext-diff";
  {
    std::istringstream iss{std::string(extra_args)};
    std::string tok;
    while (iss >> tok) {
      // 仅拦截以 ~ 开头的家目录展开与危险 git 参数，并逐 token 单引号转义防 shell 绕过
      if (tok.starts_with('~') ||
          tok == "--no-index" || tok == "--ext-diff" || tok == "--textconv" ||
          tok.starts_with("--output") || tok.starts_with("-O") ||
          tok.starts_with("--git-dir") || tok.starts_with("--work-tree") ||
          tok.starts_with("-c") || tok.starts_with("--exec")) {
        return Error::make(ErrorDomain::Sandbox, "UNSAFE_GIT_FLAG",
                           "Disallowed git flag in git_diff: " + tok);
      }
      cmd += " " + shellQuotePosixSingle(tok);
    }
  }
  agent::ProcessRequest req;
  req.command = std::move(cmd);
  req.cwd = remote_root_;
  req.timeout_ms = 15'000;
  auto res = runCommand(req, stop);
  if (!res) return res.error();
  return res->stdout_text;
}

Result<std::unique_ptr<agent::IWorldPtySession>> SshWorld::openPtySession(
    std::string_view cwd,
    int cols,
    int rows,
    agent::IWorldPtySession::DataCallback on_data,
    agent::IWorldPtySession::ExitCallback on_exit) {
  auto conn_res = connect();
  if (!conn_res) return conn_res.error();
  const auto& conn = conn_res.value();
  const std::string& home = conn->remoteHomeDir();
  auto expandTilde = [&](std::string_view p) -> std::string {
    if (p == "~") return normalizeRemotePosixPath(home, "/");
    if (p.starts_with("~/")) return normalizeRemotePosixPath(p.substr(2), home);
    return std::string(p);
  };
  const std::string root_expanded = expandTilde(remote_root_);
  const std::string raw_cwd = expandTilde(cwd);
  const std::string target_cwd =
      raw_cwd.empty() ? root_expanded : normalizeRemotePosixPath(raw_cwd, root_expanded);
  const agent::SandboxMode mode = sandboxMode();
  std::string exec_command;
  if (mode != agent::SandboxMode::DangerFullAccess) {
    // 远端交互 PTY 同样受统一沙箱策略约束：缺 bwrap 明确 SANDBOX_UNAVAILABLE，绝不裸开 shell。
    if (!probeRemoteBwrap(conn, {})) {
      return Error::make(ErrorDomain::Sandbox, "SANDBOX_UNAVAILABLE",
                         "sandbox mode \"" + std::string(agent::sandboxModeName(mode)) +
                             "\" is requested but no sandbox backend is usable on SSH host '" + host_id_ +
                             "'; refusing to open an unconfined remote PTY.");
    }
    std::string cmd = "bwrap --ro-bind / / --dev /dev --unshare-pid --proc /proc --die-with-parent";
    if (mode == agent::SandboxMode::WorkspaceWrite) {
      auto root_res = resolveCanonicalRemotePath(conn, remote_root_, false);
      const std::string root_dir = root_res ? root_res.value() : remote_root_;
      cmd += " --tmpfs /tmp --bind " + shellQuotePosixSingle(root_dir) + " " + shellQuotePosixSingle(root_dir);
    }
    cmd += " --chdir " + shellQuotePosixSingle(target_cwd) + " -- /bin/sh -i";
    exec_command = std::move(cmd);
  }
  return conn->openPtySession(
      target_cwd, cols, rows, std::move(on_data), std::move(on_exit), exec_command);
}

}  // namespace dsh::exec::ssh
