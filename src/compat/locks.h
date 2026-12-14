#pragma once

#include "base/result.h"

#include <cstdint>
#include <filesystem>
#include <memory>
#include <string_view>

namespace dsh::compat {

// Protocol A：跨进程文件锁（用于 .credentials.yaml / cordis.patch.yml / storages/*）
// 规则：独占创建 <target>.lock 写入 <pid>\n；冲突退避重试；检测死亡 PID 并经 takeover 文件原子接管。
class FileLock {
public:
  static Result<FileLock> acquire(const std::filesystem::path& target_path,
                                  int64_t max_wait_ms = 5'000);

  FileLock() = default;
  ~FileLock();
  FileLock(const FileLock&) = delete;
  FileLock& operator=(const FileLock&) = delete;
  FileLock(FileLock&& other) noexcept;
  FileLock& operator=(FileLock&& other) noexcept;

  void release() noexcept;
  bool held() const noexcept { return held_; }

private:
  explicit FileLock(std::filesystem::path lock_path) noexcept
      : lock_path_(std::move(lock_path)), held_(true) {}

  std::filesystem::path lock_path_;
  bool held_ = false;
};

// 原子落盘：同目录临时文件 + Flush/fsync + 原子替换（Win MoveFileExW 带重试 / Linux rename+dir fsync）
// owner_only_0600=true 时在 POSIX 下强制 0600 权限
Result<void> writeFileAtomic(const std::filesystem::path& target_path,
                             std::string_view bytes,
                             bool owner_only_0600 = false);

// Protocol B：会话写租约（用于 sessions/<proj>/<id>/）
// Windows：命名内核信号量 Local\dsh-session-lock-<sha256(lowercase(resolve(session.lock)))>（绝不创建锁文件）
// Linux：session.lock 上 flock(LOCK_EX|LOCK_NB) + (st_dev, st_ino) 强校验
class SessionWriteLease {
public:
  static Result<SessionWriteLease> tryAcquire(const std::filesystem::path& session_dir);

  SessionWriteLease();
  ~SessionWriteLease();
  SessionWriteLease(const SessionWriteLease&) = delete;
  SessionWriteLease& operator=(const SessionWriteLease&) = delete;
  SessionWriteLease(SessionWriteLease&& other) noexcept;
  SessionWriteLease& operator=(SessionWriteLease&& other) noexcept;

  void release() noexcept;
  bool held() const noexcept;

private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace dsh::compat
