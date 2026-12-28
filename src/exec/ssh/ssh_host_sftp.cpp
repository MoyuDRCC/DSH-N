#include "exec/ssh/ssh_host_connection_impl.h"

#include "base/crypto.h"

#include <algorithm>
#include <cstring>
#include <vector>

namespace dsh::exec::ssh {

using detail::lastLibssh2ErrorText;

namespace {

std::string resolveSftpPath(std::string_view raw_path, std::string_view remote_home) {
  const std::string home = remote_home.empty() ? "/" : std::string(remote_home);
  if (raw_path.empty() || raw_path == "~") return normalizeRemotePosixPath(home, "/");
  if (raw_path.starts_with("~/")) return normalizeRemotePosixPath(raw_path.substr(2), home);
  return normalizeRemotePosixPath(raw_path, home);
}

}  // namespace

Result<std::string> SshHostConnection::sftpRealpath(std::string_view remote_path) {
  const std::string path_str = resolveSftpPath(remote_path, impl_->remote_home);
  return impl_->runSyncOnPump([&]() -> Result<std::string> {
    char resolved[4096]{};
    const int rc = impl_->driveEagain([&]() {
      return libssh2_sftp_symlink_ex(
          impl_->sftp, path_str.c_str(), static_cast<unsigned int>(path_str.size()),
          resolved, sizeof(resolved) - 1, LIBSSH2_SFTP_REALPATH);
    });
    if (rc < 0) {
      return Error::make(ErrorDomain::Io, "SSH_SFTP_REALPATH_FAILED",
                         lastLibssh2ErrorText(impl_->session, "SFTP realpath failed for " + path_str));
    }
    return std::string(resolved, static_cast<size_t>(rc));
  });
}

Result<SshRemoteStat> SshHostConnection::sftpStat(std::string_view remote_path, bool follow_symlinks) {
  const std::string path_str = resolveSftpPath(remote_path, impl_->remote_home);
  return impl_->runSyncOnPump([&]() -> Result<SshRemoteStat> {
    LIBSSH2_SFTP_ATTRIBUTES attrs{};
    const int rc = impl_->driveEagain([&]() {
      return libssh2_sftp_stat_ex(
          impl_->sftp, path_str.c_str(), static_cast<unsigned int>(path_str.size()),
          follow_symlinks ? LIBSSH2_SFTP_STAT : LIBSSH2_SFTP_LSTAT, &attrs);
    });
    if (rc < 0) {
      if (rc == LIBSSH2_ERROR_SFTP_PROTOCOL) {
        const unsigned long fx = libssh2_sftp_last_error(impl_->sftp);
        if (fx == LIBSSH2_FX_NO_SUCH_FILE || fx == LIBSSH2_FX_NO_SUCH_PATH) {
          return SshRemoteStat{};
        }
      }
      return Error::make(ErrorDomain::Io, "SSH_SFTP_STAT_FAILED",
                         lastLibssh2ErrorText(impl_->session, "SFTP stat failed for " + path_str));
    }
    SshRemoteStat st;
    st.exists = true;
    if ((attrs.flags & LIBSSH2_SFTP_ATTR_PERMISSIONS) != 0) {
      st.permissions = static_cast<uint32_t>(attrs.permissions);
      st.is_dir = LIBSSH2_SFTP_S_ISDIR(attrs.permissions);
      st.is_regular = LIBSSH2_SFTP_S_ISREG(attrs.permissions);
      st.is_symlink = LIBSSH2_SFTP_S_ISLNK(attrs.permissions);
    }
    if ((attrs.flags & LIBSSH2_SFTP_ATTR_SIZE) != 0) st.size_bytes = static_cast<uint64_t>(attrs.filesize);
    if ((attrs.flags & LIBSSH2_SFTP_ATTR_ACMODTIME) != 0) st.mtime_sec = static_cast<int64_t>(attrs.mtime);
    return st;
  });
}

Result<std::vector<agent::DirEntry>> SshHostConnection::sftpListDir(std::string_view remote_dir) {
  const std::string dir_str = resolveSftpPath(remote_dir, impl_->remote_home);
  return impl_->runSyncOnPump([&]() -> Result<std::vector<agent::DirEntry>> {
    LIBSSH2_SFTP_HANDLE* dir_h = nullptr;
    const int orc = impl_->driveEagain([&]() -> int {
      dir_h = libssh2_sftp_opendir(impl_->sftp, dir_str.c_str());
      if (dir_h != nullptr) return 0;
      const int err = libssh2_session_last_errno(impl_->session);
      return err == LIBSSH2_ERROR_EAGAIN ? LIBSSH2_ERROR_EAGAIN : err;
    });
    if (orc < 0 || dir_h == nullptr) {
      return Error::make(ErrorDomain::Io, "SSH_SFTP_OPENDIR_FAILED",
                         lastLibssh2ErrorText(impl_->session, "Cannot open remote dir " + dir_str));
    }
    std::vector<agent::DirEntry> entries;
    char name_buf[1024];
    for (;;) {
      LIBSSH2_SFTP_ATTRIBUTES attrs{};
      const int rrc = impl_->driveEagain([&]() {
        return libssh2_sftp_readdir_ex(dir_h, name_buf, sizeof(name_buf) - 1, nullptr, 0, &attrs);
      });
      if (rrc == 0) break;
      if (rrc < 0) {
        (void)impl_->driveEagain([&]() { return libssh2_sftp_closedir(dir_h); });
        return Error::make(ErrorDomain::Io, "SSH_SFTP_READDIR_FAILED", "SFTP readdir failed");
      }
      std::string name(name_buf, static_cast<size_t>(rrc));
      if (name == "." || name == "..") continue;
      agent::DirEntry e;
      e.name = name;
      e.path = (dir_str == "/" ? "/" : (dir_str + "/")) + name;
      e.is_dir = ((attrs.flags & LIBSSH2_SFTP_ATTR_PERMISSIONS) != 0) &&
                 LIBSSH2_SFTP_S_ISDIR(attrs.permissions);
      e.size_bytes = ((attrs.flags & LIBSSH2_SFTP_ATTR_SIZE) != 0)
                         ? static_cast<uint64_t>(attrs.filesize)
                         : 0;
      entries.push_back(std::move(e));
    }
    (void)impl_->driveEagain([&]() { return libssh2_sftp_closedir(dir_h); });
    std::sort(entries.begin(), entries.end(),
              [](const agent::DirEntry& a, const agent::DirEntry& b) {
                if (a.is_dir != b.is_dir) return a.is_dir > b.is_dir;
                return a.name < b.name;
              });
    return entries;
  });
}

Result<std::string> SshHostConnection::sftpReadBytes(std::string_view remote_path,
                                                     size_t max_bytes,
                                                     bool& out_truncated,
                                                     std::stop_token stop) {
  out_truncated = false;
  std::string acc;
  auto dl = sftpDownloadStream(
      remote_path,
      [&](std::span<const uint8_t> chunk) -> Result<void> {
        if (acc.size() + chunk.size() > max_bytes) {
          const size_t remain = max_bytes > acc.size() ? (max_bytes - acc.size()) : 0;
          if (remain > 0) acc.append(reinterpret_cast<const char*>(chunk.data()), remain);
          out_truncated = true;
          return Error::make(ErrorDomain::Cancelled, "SFTP_READ_CAPPED", "Reached max_bytes");
        }
        acc.append(reinterpret_cast<const char*>(chunk.data()), chunk.size());
        return {};
      },
      stop);
  if (!dl && dl.error().code != "SFTP_READ_CAPPED") return dl.error();
  return acc;
}

Result<std::string> SshHostConnection::sftpReadRange(std::string_view remote_path,
                                                     uint64_t offset,
                                                     uint64_t count,
                                                     std::stop_token stop) {
  if (count == 0) return std::string{};
  const std::string path_str = resolveSftpPath(remote_path, impl_->remote_home);
  auto fh_res = impl_->runSyncOnPump([&]() -> Result<LIBSSH2_SFTP_HANDLE*> {
    LIBSSH2_SFTP_HANDLE* fh = nullptr;
    const int orc = impl_->driveEagain(
        [&]() -> int {
          fh = libssh2_sftp_open_ex(impl_->sftp, path_str.c_str(), static_cast<unsigned int>(path_str.size()),
                                   LIBSSH2_FXF_READ, 0, LIBSSH2_SFTP_OPENFILE);
          if (fh == nullptr) {
            const int err = libssh2_session_last_errno(impl_->session);
            return err == LIBSSH2_ERROR_EAGAIN ? LIBSSH2_ERROR_EAGAIN : err;
          }
          libssh2_sftp_seek64(fh, offset);
          return 0;
        },
        stop);
    if (orc < 0 || fh == nullptr) {
      return Error::make(ErrorDomain::Io, "SSH_SFTP_OPEN_FAILED",
                         lastLibssh2ErrorText(impl_->session, "Cannot open remote file " + path_str));
    }
    return fh;
  });
  if (!fh_res) return fh_res.error();
  LIBSSH2_SFTP_HANDLE* fh = fh_res.value();
  auto closeHandle = [&]() {
    (void)impl_->runSyncOnPump([&]() -> Result<void> {
      (void)impl_->driveEagain([&]() { return libssh2_sftp_close_handle(fh); });
      return {};
    });
  };

  std::string out;
  out.reserve(static_cast<size_t>(std::min<uint64_t>(count, 1024u * 1024u)));
  std::vector<char> buf(64u * 1024u);
  uint64_t remaining = count;
  while (remaining > 0) {
    if (stop.stop_requested()) {
      closeHandle();
      return Error::make(ErrorDomain::Cancelled, "SSH_TRANSFER_CANCELLED", "SFTP read cancelled");
    }
    const size_t want = static_cast<size_t>(std::min<uint64_t>(remaining, buf.size()));
    auto chunk_res = impl_->runSyncOnPump([&]() -> Result<ssize_t> {
      const ssize_t nr = impl_->driveEagain(
          [&]() -> int {
            return static_cast<int>(libssh2_sftp_read(fh, buf.data(), want));
          },
          stop);
      if (nr < 0) return Error::make(ErrorDomain::Io, "SSH_SFTP_READ_FAILED", "SFTP read failed");
      return nr;
    });
    if (!chunk_res) {
      closeHandle();
      return chunk_res.error();
    }
    const ssize_t nr = chunk_res.value();
    if (nr == 0) break;
    out.append(buf.data(), static_cast<size_t>(nr));
    remaining -= static_cast<uint64_t>(nr);
  }
  closeHandle();
  return out;
}

Result<uint64_t> SshHostConnection::sftpDownloadStream(
    std::string_view remote_path,
    const std::function<Result<void>(std::span<const uint8_t>)>& on_chunk,
    std::stop_token stop) {
  const std::string path_str = resolveSftpPath(remote_path, impl_->remote_home);
  auto fh_res = impl_->runSyncOnPump([&]() -> Result<LIBSSH2_SFTP_HANDLE*> {
    LIBSSH2_SFTP_HANDLE* fh = nullptr;
    const int orc = impl_->driveEagain(
        [&]() -> int {
          fh = libssh2_sftp_open_ex(
              impl_->sftp, path_str.c_str(), static_cast<unsigned int>(path_str.size()),
              LIBSSH2_FXF_READ, 0, LIBSSH2_SFTP_OPENFILE);
          if (fh != nullptr) return 0;
          const int err = libssh2_session_last_errno(impl_->session);
          return err == LIBSSH2_ERROR_EAGAIN ? LIBSSH2_ERROR_EAGAIN : err;
        },
        stop);
    if (orc < 0 || fh == nullptr) {
      return Error::make(ErrorDomain::Io, "SSH_SFTP_OPEN_FAILED",
                         lastLibssh2ErrorText(impl_->session, "Cannot open remote file " + path_str));
    }
    return fh;
  });
  if (!fh_res) return fh_res.error();
  LIBSSH2_SFTP_HANDLE* fh = fh_res.value();

  auto closeHandle = [&]() {
    (void)impl_->runSyncOnPump([&]() -> Result<void> {
      (void)impl_->driveEagain([&]() { return libssh2_sftp_close_handle(fh); });
      return {};
    });
  };

  uint64_t total = 0;
  std::vector<uint8_t> buf(64u * 1024u);
  for (;;) {
    if (stop.stop_requested()) {
      closeHandle();
      return Error::make(ErrorDomain::Cancelled, "SSH_TRANSFER_CANCELLED", "SFTP download cancelled");
    }
    auto chunk_res = impl_->runSyncOnPump([&]() -> Result<ssize_t> {
      const ssize_t nr = impl_->driveEagain(
          [&]() -> int {
            return static_cast<int>(libssh2_sftp_read(
                fh, reinterpret_cast<char*>(buf.data()), buf.size()));
          },
          stop);
      if (nr < 0) return Error::make(ErrorDomain::Io, "SSH_SFTP_READ_FAILED", "SFTP read failed");
      return nr;
    });
    if (!chunk_res) {
      closeHandle();
      return chunk_res.error();
    }
    const ssize_t nr = chunk_res.value();
    if (nr == 0) break;
    total += static_cast<uint64_t>(nr);
    if (auto cb_res = on_chunk(std::span<const uint8_t>(buf.data(), static_cast<size_t>(nr))); !cb_res) {
      closeHandle();
      return cb_res.error();
    }
  }
  closeHandle();
  return total;
}

Result<uint64_t> SshHostConnection::sftpUploadStream(
    std::string_view remote_path,
    bool create_dirs,
    const std::function<Result<size_t>(std::span<uint8_t>)>& read_next_chunk,
    std::stop_token stop) {
  const std::string target_str = resolveSftpPath(remote_path, impl_->remote_home);
  const size_t last_slash = target_str.rfind('/');
  const std::string parent_dir = (last_slash == 0 || last_slash == std::string::npos)
                                     ? "/"
                                     : target_str.substr(0, last_slash);
  const std::string tmp_path =
      (parent_dir == "/" ? "/.dsh-tmp-" : (parent_dir + "/.dsh-tmp-")) +
      crypto::randomUuidV4();
  // 覆盖已有文件时保留原权限位：临时文件固定 0644，rename 后恢复目标的 mode（0755 可执行脚本等）。
  auto old_stat = sftpStat(remote_path, true);
  if (!old_stat) return old_stat.error();
  const uint32_t preserved_mode = (old_stat->exists && !old_stat->is_dir) ? old_stat->permissions : 0;

  if (create_dirs && parent_dir != "/") {
    auto mkdir_res = impl_->runSyncOnPump([&]() -> Result<void> {
      std::string cur;
      size_t pos = 1;
      while (pos <= parent_dir.size()) {
        const size_t next = parent_dir.find('/', pos);
        cur = parent_dir.substr(0, next == std::string::npos ? std::string::npos : next);
        (void)impl_->driveEagain(
            [&]() {
              return libssh2_sftp_mkdir_ex(
                  impl_->sftp, cur.c_str(), static_cast<unsigned int>(cur.size()), 0755);
            },
            stop);
        if (next == std::string::npos) break;
        pos = next + 1;
      }
      return {};
    });
    if (!mkdir_res) return mkdir_res.error();
  }

  auto fh_res = impl_->runSyncOnPump([&]() -> Result<LIBSSH2_SFTP_HANDLE*> {
    LIBSSH2_SFTP_HANDLE* fh = nullptr;
    const int orc = impl_->driveEagain(
        [&]() -> int {
          fh = libssh2_sftp_open_ex(
              impl_->sftp, tmp_path.c_str(), static_cast<unsigned int>(tmp_path.size()),
              LIBSSH2_FXF_WRITE | LIBSSH2_FXF_CREAT | LIBSSH2_FXF_TRUNC,
              LIBSSH2_SFTP_S_IRUSR | LIBSSH2_SFTP_S_IWUSR | LIBSSH2_SFTP_S_IRGRP | LIBSSH2_SFTP_S_IROTH,
              LIBSSH2_SFTP_OPENFILE);
          if (fh != nullptr) return 0;
          const int err = libssh2_session_last_errno(impl_->session);
          return err == LIBSSH2_ERROR_EAGAIN ? LIBSSH2_ERROR_EAGAIN : err;
        },
        stop);
    if (orc < 0 || fh == nullptr) {
      return Error::make(ErrorDomain::Io, "SSH_SFTP_WRITE_OPEN_FAILED",
                         lastLibssh2ErrorText(impl_->session, "Cannot create temp remote file " + tmp_path));
    }
    return fh;
  });
  if (!fh_res) return fh_res.error();
  LIBSSH2_SFTP_HANDLE* fh = fh_res.value();

  auto abortTemp = [&]() {
    (void)impl_->runSyncOnPump([&]() -> Result<void> {
      (void)impl_->driveEagain([&]() { return libssh2_sftp_close_handle(fh); });
      (void)impl_->driveEagain([&]() {
        return libssh2_sftp_unlink_ex(
            impl_->sftp, tmp_path.c_str(), static_cast<unsigned int>(tmp_path.size()));
      });
      return {};
    });
  };

  uint64_t total_written = 0;
  std::vector<uint8_t> buf(64u * 1024u);
  for (;;) {
    if (stop.stop_requested()) {
      abortTemp();
      return Error::make(ErrorDomain::Cancelled, "SSH_TRANSFER_CANCELLED", "SFTP upload cancelled");
    }
    auto rd = read_next_chunk(std::span<uint8_t>(buf.data(), buf.size()));
    if (!rd) {
      abortTemp();
      return rd.error();
    }
    const size_t chunk_len = rd.value();
    if (chunk_len == 0) break;

    auto wr = impl_->runSyncOnPump([&]() -> Result<void> {
      size_t off = 0;
      while (off < chunk_len) {
        const int n = impl_->driveEagain(
            [&]() -> int {
              return static_cast<int>(libssh2_sftp_write(
                  fh, reinterpret_cast<const char*>(buf.data() + off), chunk_len - off));
            },
            stop);
        if (n <= 0) return Error::make(ErrorDomain::Io, "SSH_SFTP_WRITE_FAILED", "SFTP write failed");
        off += static_cast<size_t>(n);
      }
      return {};
    });
    if (!wr) {
      abortTemp();
      return wr.error();
    }
    total_written += chunk_len;
  }

  auto commit_res = impl_->runSyncOnPump([&]() -> Result<void> {
    (void)impl_->driveEagain([&]() { return libssh2_sftp_close_handle(fh); });
    if (preserved_mode != 0) {
      // 在 publish 之前给临时文件设回原 mode：setstat 失败时目标保持不动，不出现“内容已换但报失败”。
      LIBSSH2_SFTP_ATTRIBUTES attrs{};
      attrs.flags = LIBSSH2_SFTP_ATTR_PERMISSIONS;
      attrs.permissions = preserved_mode;
      const int mode_rc = impl_->driveEagain([&]() {
        return libssh2_sftp_stat_ex(impl_->sftp, tmp_path.c_str(), static_cast<unsigned int>(tmp_path.size()),
                                    LIBSSH2_SFTP_SETSTAT, &attrs);
      });
      if (mode_rc < 0) {
        (void)impl_->driveEagain([&]() {
          return libssh2_sftp_unlink_ex(
              impl_->sftp, tmp_path.c_str(), static_cast<unsigned int>(tmp_path.size()));
        });
        return Error::make(ErrorDomain::Io, "SSH_SFTP_SETSTAT_FAILED",
                           lastLibssh2ErrorText(impl_->session, "Failed to preserve permissions on " + target_str));
      }
    }
    int ren_rc = impl_->driveEagain([&]() {
      return libssh2_sftp_rename_ex(
          impl_->sftp, tmp_path.c_str(), static_cast<unsigned int>(tmp_path.size()),
          target_str.c_str(), static_cast<unsigned int>(target_str.size()),
          LIBSSH2_SFTP_RENAME_OVERWRITE | LIBSSH2_SFTP_RENAME_ATOMIC | LIBSSH2_SFTP_RENAME_NATIVE);
    });
    if (ren_rc < 0) {
      (void)impl_->driveEagain([&]() {
        return libssh2_sftp_unlink_ex(
            impl_->sftp, target_str.c_str(), static_cast<unsigned int>(target_str.size()));
      });
      ren_rc = impl_->driveEagain([&]() {
        return libssh2_sftp_rename_ex(
            impl_->sftp, tmp_path.c_str(), static_cast<unsigned int>(tmp_path.size()),
            target_str.c_str(), static_cast<unsigned int>(target_str.size()), 0);
      });
    }
    if (ren_rc < 0) {
      (void)impl_->driveEagain([&]() {
        return libssh2_sftp_unlink_ex(
            impl_->sftp, tmp_path.c_str(), static_cast<unsigned int>(tmp_path.size()));
      });
      return Error::make(ErrorDomain::Io, "SSH_SFTP_RENAME_FAILED",
                         lastLibssh2ErrorText(impl_->session, "Atomic SFTP rename failed for " + target_str));
    }
    return {};
  });
  if (!commit_res) return commit_res.error();
  return total_written;
}

Result<void> SshHostConnection::sftpWriteAtomic(std::string_view remote_path,
                                                std::string_view content,
                                                bool create_dirs,
                                                std::stop_token stop) {
  size_t pos = 0;
  auto res = sftpUploadStream(
      remote_path,
      create_dirs,
      [&](std::span<uint8_t> dst) -> Result<size_t> {
        if (pos >= content.size()) return size_t{0};
        const size_t n = std::min(dst.size(), content.size() - pos);
        std::memcpy(dst.data(), content.data() + pos, n);
        pos += n;
        return n;
      },
      stop);
  if (!res) return res.error();
  return {};
}

Result<void> SshHostConnection::sftpSetPermissions(std::string_view remote_path, uint32_t permissions) {
  const std::string p = resolveSftpPath(remote_path, impl_->remote_home);
  return impl_->runSyncOnPump([&]() -> Result<void> {
    LIBSSH2_SFTP_ATTRIBUTES attrs{};
    attrs.flags = LIBSSH2_SFTP_ATTR_PERMISSIONS;
    attrs.permissions = static_cast<unsigned long>(permissions);
    const int rc = impl_->driveEagain([&]() {
      return libssh2_sftp_stat_ex(impl_->sftp, p.c_str(), static_cast<unsigned int>(p.size()), LIBSSH2_SFTP_SETSTAT, &attrs);
    });
    if (rc < 0) {
      return Error::make(ErrorDomain::Io, "SSH_SFTP_SETSTAT_FAILED",
                         lastLibssh2ErrorText(impl_->session, "Failed to set permissions on remote file " + p));
    }
    return {};
  });
}

Result<void> SshHostConnection::sftpRemoveFile(std::string_view remote_path) {
  const std::string p = resolveSftpPath(remote_path, impl_->remote_home);
  return impl_->runSyncOnPump([&]() -> Result<void> {
    const int rc = impl_->driveEagain([&]() {
      return libssh2_sftp_unlink_ex(impl_->sftp, p.c_str(), static_cast<unsigned int>(p.size()));
    });
    if (rc < 0) {
      return Error::make(ErrorDomain::Io, "SSH_SFTP_UNLINK_FAILED",
                         lastLibssh2ErrorText(impl_->session, "Failed to delete remote file " + p));
    }
    return {};
  });
}

}  // namespace dsh::exec::ssh
