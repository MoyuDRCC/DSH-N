#include "compat/locks.h"

#include "base/crypto.h"
#include "base/utf.h"
#include "compat/paths.h"

#include <algorithm>
#include <chrono>
#include <cctype>
#include <fstream>
#include <thread>

#if defined(_WIN32)
#  include <windows.h>
#else
#  include <cerrno>
#  include <fcntl.h>
#  include <signal.h>
#  include <sys/file.h>
#  include <sys/stat.h>
#  include <unistd.h>
#endif

namespace dsh::compat {

namespace {

uint64_t currentPid() noexcept {
#if defined(_WIN32)
  return static_cast<uint64_t>(GetCurrentProcessId());
#else
  return static_cast<uint64_t>(::getpid());
#endif
}

bool isProcessAlive(uint64_t pid) noexcept {
  if (pid == 0) return false;
#if defined(_WIN32)
  HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, static_cast<DWORD>(pid));
  if (!h) {
    // 权限拒绝意味着进程存在但属主不同
    return GetLastError() == ERROR_ACCESS_DENIED;
  }
  DWORD code = 0;
  const BOOL ok = GetExitCodeProcess(h, &code);
  CloseHandle(h);
  return ok && code == STILL_ACTIVE;
#else
  const int rc = ::kill(static_cast<pid_t>(pid), 0);
  if (rc == 0) return true;
  return errno == EPERM;
#endif
}

bool tryCreateExclusiveLockFile(const std::filesystem::path& lock_path, std::string_view content) {
#if defined(_WIN32)
  HANDLE h = CreateFileW(lock_path.c_str(), GENERIC_WRITE, 0, nullptr,
                         CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (h == INVALID_HANDLE_VALUE) return false;
  DWORD written = 0;
  WriteFile(h, content.data(), static_cast<DWORD>(content.size()), &written, nullptr);
  FlushFileBuffers(h);
  CloseHandle(h);
  return true;
#else
  const int fd = ::open(lock_path.c_str(), O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC, 0600);
  if (fd < 0) return false;
  (void)::write(fd, content.data(), content.size());
  ::fsync(fd);
  ::close(fd);
  return true;
#endif
}

uint64_t readLockPid(const std::filesystem::path& lock_path) {
  std::ifstream in(lock_path, std::ios::binary);
  if (!in.is_open()) return 0;
  std::string line;
  std::getline(in, line);
  uint64_t pid = 0;
  for (char c : line) {
    if (c >= '0' && c <= '9') {
      pid = pid * 10 + static_cast<uint64_t>(c - '0');
    } else if (c == '\r' || c == '\n' || c == ' ') {
      break;
    } else {
      return 0;
    }
  }
  return pid;
}

#if defined(_WIN32)
// 对宽字符串做全 Unicode 大小写折叠
std::string toLowerUnicodeUtf8(const std::wstring& ws) {
  if (ws.empty()) return {};
  const int need = LCMapStringEx(LOCALE_NAME_INVARIANT, LCMAP_LOWERCASE, ws.c_str(),
                                 static_cast<int>(ws.size()), nullptr, 0, nullptr, nullptr, 0);
  if (need > 0) {
    std::wstring lowered(static_cast<size_t>(need), L'\0');
    if (LCMapStringEx(LOCALE_NAME_INVARIANT, LCMAP_LOWERCASE, ws.c_str(),
                      static_cast<int>(ws.size()), lowered.data(), need, nullptr, nullptr, 0) > 0) {
      return utf::wideToUtf8(lowered);
    }
  }
  std::wstring fallback = ws;
  CharLowerBuffW(fallback.data(), static_cast<DWORD>(fallback.size()));
  return utf::wideToUtf8(fallback);
}
#endif

}  // namespace

// ---- Protocol A: FileLock ----

Result<FileLock> FileLock::acquire(const std::filesystem::path& target_path, int64_t max_wait_ms) {
  std::error_code ec;
  const auto long_target = toNativeLongPath(target_path);
  if (long_target.has_parent_path()) {
    std::filesystem::create_directories(long_target.parent_path(), ec);
  }
  auto lock_path = long_target;
  lock_path += ".lock";
  lock_path = toNativeLongPath(lock_path);

  const std::string pid_payload = std::to_string(currentPid()) + "\n";
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(std::max<int64_t>(max_wait_ms, 50));
  int64_t backoff_ms = 20;

  while (true) {
    if (tryCreateExclusiveLockFile(lock_path, pid_payload)) {
      return FileLock(lock_path);
    }

    // 检查是否存在陈旧锁（持有 PID 已死亡，或 0 字节崩溃残留超过 3 秒）
    const uint64_t holder_pid = readLockPid(lock_path);
    const bool stale_dead = (holder_pid != 0 && !isProcessAlive(holder_pid));
    bool stale_empty = false;
    if (holder_pid == 0) {
      std::error_code mtime_ec;
      const auto mtime = std::filesystem::last_write_time(lock_path, mtime_ec);
      if (!mtime_ec && (std::filesystem::file_time_type::clock::now() - mtime) > std::chrono::seconds(3)) {
        stale_empty = true;
      }
    }
    if (stale_dead || stale_empty) {
      // 按陈旧锁记录计算确定性 takeover 哈希，使所有竞争者串行互斥接管
      const std::string dead_record = stale_dead ? (std::to_string(holder_pid) + "\n") : std::string{"empty\n"};
      const std::string tag = crypto::sha256Hex(dead_record).substr(0, 16);
      auto takeover = lock_path;
      takeover += ".takeover-" + tag;
      takeover = toNativeLongPath(takeover);
      if (tryCreateExclusiveLockFile(takeover, pid_payload)) {
        // 再次确认锁内仍是那个陈旧状态（空锁需复核修改时间仍超过 3 秒，防止误删新建锁）
        bool still_stale = (readLockPid(lock_path) == holder_pid);
        if (still_stale && stale_empty) {
          std::error_code mtime_ec;
          const auto mtime = std::filesystem::last_write_time(toNativeLongPath(lock_path), mtime_ec);
          still_stale = !mtime_ec &&
                        (std::filesystem::file_time_type::clock::now() - mtime) > std::chrono::seconds(3);
        }
        if (still_stale) {
          std::filesystem::remove(lock_path, ec);
        }
        std::filesystem::remove(takeover, ec);
        if (tryCreateExclusiveLockFile(lock_path, pid_payload)) {
          return FileLock(lock_path);
        }
      }
    }

    if (std::chrono::steady_clock::now() >= deadline) {
      return Error::make(ErrorDomain::LockContention, "FILE_LOCK_TIMEOUT",
                         "Timed out acquiring file lock: " + utf::wideToUtf8(lock_path.wstring()), true);
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(backoff_ms));
    backoff_ms = std::min<int64_t>(backoff_ms * 2, 200);
  }
}

FileLock::~FileLock() {
  release();
}

FileLock::FileLock(FileLock&& other) noexcept
    : lock_path_(std::move(other.lock_path_)), held_(other.held_) {
  other.held_ = false;
}

FileLock& FileLock::operator=(FileLock&& other) noexcept {
  if (this != &other) {
    release();
    lock_path_ = std::move(other.lock_path_);
    held_ = other.held_;
    other.held_ = false;
  }
  return *this;
}

void FileLock::release() noexcept {
  if (!held_) return;
  held_ = false;
  std::error_code ec;
  std::filesystem::remove(lock_path_, ec);
}

// ---- Atomic File Write ----

namespace {

// 原子写的临时文件名是 `<目标名>.tmp-<16hex>`；上次崩溃可能遗留，写前清理超过 5 分钟未修改的。
// 清理时同时识别旧版 36 位 UUID 后缀，避免升级前崩溃遗留物永久残留。
constexpr std::chrono::minutes kStaleTempAge{5};

bool isLowerHexName(std::wstring_view s) noexcept {
  if (s.empty()) return false;
  for (const wchar_t c : s) {
    if (!((c >= L'0' && c <= L'9') || (c >= L'a' && c <= L'f'))) return false;
  }
  return true;
}

bool isUuidName(std::wstring_view s) noexcept {
  if (s.size() != 36) return false;
  for (size_t i = 0; i < s.size(); ++i) {
    if (i == 8 || i == 13 || i == 18 || i == 23) {
      if (s[i] != L'-') return false;
    } else if (!((s[i] >= L'0' && s[i] <= L'9') || (s[i] >= L'a' && s[i] <= L'f'))) {
      return false;
    }
  }
  return true;
}

void removeStaleAtomicTemps(const std::filesystem::path& target_path) {
  if (!target_path.has_parent_path()) return;
  const auto prefix = target_path.filename().wstring() + L".tmp-";
  const auto now = std::filesystem::file_time_type::clock::now();
  std::error_code ec;
  for (std::filesystem::directory_iterator it(target_path.parent_path(), ec), end; !ec && it != end;
       it.increment(ec)) {
    std::error_code file_ec;
    if (!it->is_regular_file(file_ec)) continue;
    const auto name = it->path().filename().wstring();
    if (name.size() <= prefix.size() || name.compare(0, prefix.size(), prefix) != 0) continue;
    const std::wstring_view suffix(name.data() + prefix.size(), name.size() - prefix.size());
    if (!((suffix.size() == 16 && isLowerHexName(suffix)) ||
          (suffix.size() == 36 && isUuidName(suffix)))) {
      continue;
    }
    const auto mtime = it->last_write_time(file_ec);
    if (!file_ec && now - mtime > kStaleTempAge) std::filesystem::remove(it->path(), file_ec);
  }
}

// 临时名在原始目标路径上拼接后再统一转长路径：否则目标长度 <220 未加 \\?\ 前缀时，
// 追加 ".tmp-" 后缀会使无 System32 长路径前缀的临时文件全路径越过 MAX_PATH。
std::filesystem::path makeAtomicTempPath(const std::filesystem::path& raw_target_path) {
  std::string hex;
  hex.reserve(16);
  for (const char c : crypto::randomUuidV4()) {
    if (c != '-' && hex.size() < 16) hex.push_back(c);
  }
  auto tmp = raw_target_path;
  tmp += ".tmp-" + hex;
  return toNativeLongPath(tmp);
}

}  // namespace

Result<void> writeFileAtomic(const std::filesystem::path& raw_target_path,
                             std::string_view bytes,
                             bool owner_only_0600) {
  const auto target_path = toNativeLongPath(raw_target_path);
  std::error_code ec;
  if (target_path.has_parent_path()) {
    std::filesystem::create_directories(target_path.parent_path(), ec);
    if (ec) {
      return Error::make(ErrorDomain::Io, "MKDIR_FAILED",
                         "Failed to create parent directory: " + ec.message());
    }
  }

  removeStaleAtomicTemps(target_path);

  auto tmp_path = makeAtomicTempPath(raw_target_path);

#if defined(_WIN32)
  (void)owner_only_0600;
  // 独占创建（CREATE_NEW）：撞名时换新随机后缀重试，绝不截断已有文件
  HANDLE h = INVALID_HANDLE_VALUE;
  DWORD last_open_err = 0;
  for (int attempt = 0; attempt < 4; ++attempt) {
    h = CreateFileW(tmp_path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h != INVALID_HANDLE_VALUE) break;
    last_open_err = GetLastError();
    tmp_path = makeAtomicTempPath(raw_target_path);
  }
  if (h == INVALID_HANDLE_VALUE) {
    return Error::make(ErrorDomain::Io, "TMP_OPEN_FAILED",
                       "Failed to create temp file for atomic write (win32=" +
                           std::to_string(last_open_err) + ")");
  }
  size_t written_total = 0;
  while (written_total < bytes.size()) {
    const DWORD chunk = static_cast<DWORD>(std::min<size_t>(bytes.size() - written_total, 1u << 24));
    DWORD written = 0;
    if (!WriteFile(h, bytes.data() + written_total, chunk, &written, nullptr)) {
      CloseHandle(h);
      std::filesystem::remove(tmp_path, ec);
      return Error::make(ErrorDomain::Io, "WRITE_FAILED", "Failed to write temp file");
    }
    written_total += written;
  }
  FlushFileBuffers(h);
  CloseHandle(h);

  // Windows 杀软/索引器可能短暂占住目标文件，执行 8 次指数退避重试
  int64_t wait_ms = 20;
  bool replaced = false;
  DWORD last_err = 0;
  for (int attempt = 0; attempt < 8; ++attempt) {
    if (MoveFileExW(tmp_path.c_str(), target_path.c_str(),
                    MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
      replaced = true;
      break;
    }
    last_err = GetLastError();
    std::this_thread::sleep_for(std::chrono::milliseconds(wait_ms));
    wait_ms = std::min<int64_t>(wait_ms * 2, 200);
  }
  if (!replaced) {
    std::filesystem::remove(tmp_path, ec);
    return Error::make(ErrorDomain::Io, "ATOMIC_RENAME_FAILED",
                       "MoveFileExW failed (win32=" + std::to_string(last_err) + ")");
  }
  return Result<void>::success();
#else
  // 替换既有文件时保留其 rwx 权限位；新建文件默认 0644（受宿主 umask 约束）。
  // 用 lstat 取目标自身元数据：目标为符号链接时拒绝替换，既不跟随链接也不继承链接目标的权限。
  mode_t existing_mode = 0;
  bool preserve_mode = false;
  auto read_target_mode = [&]() -> bool {
    preserve_mode = false;
    struct stat target_stat {};
    if (::lstat(target_path.c_str(), &target_stat) != 0) return errno == ENOENT;
    if (S_ISLNK(target_stat.st_mode)) return false;
    if (S_ISREG(target_stat.st_mode)) {
      existing_mode = target_stat.st_mode & 0777;
      preserve_mode = true;
    }
    return true;
  };
  if (!read_target_mode()) {
    return Error::make(ErrorDomain::Io, "ATOMIC_TARGET_SYMLINK",
                       "Refusing to atomically replace a symbolic link");
  }
  const mode_t mode = preserve_mode ? existing_mode : (owner_only_0600 ? 0600 : 0644);
  // 独占创建（O_EXCL）：撞名时换新 UUID 重试，绝不截断已有文件
  int fd = -1;
  for (int attempt = 0; attempt < 4; ++attempt) {
    fd = ::open(tmp_path.c_str(), O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC, mode);
    if (fd >= 0 || errno != EEXIST) break;
    tmp_path = makeAtomicTempPath(raw_target_path);
  }
  if (fd < 0) {
    return Error::make(ErrorDomain::Io, "TMP_OPEN_FAILED", "Failed to open temp file for atomic write");
  }
  size_t written_total = 0;
  while (written_total < bytes.size()) {
    const ssize_t n = ::write(fd, bytes.data() + written_total, bytes.size() - written_total);
    if (n < 0) {
      if (errno == EINTR) continue;
      ::close(fd);
      ::unlink(tmp_path.c_str());
      return Error::make(ErrorDomain::Io, "WRITE_FAILED", "Failed writing temp file");
    }
    written_total += static_cast<size_t>(n);
  }
  // 写完内容后复核目标权限，缩小 lstat 与 rename 之间权限变化的窗口；fchmod 失败必须清理临时文件并报错。
  if (!read_target_mode()) {
    ::close(fd);
    ::unlink(tmp_path.c_str());
    return Error::make(ErrorDomain::Io, "ATOMIC_TARGET_SYMLINK",
                       "Refusing to atomically replace a symbolic link");
  }
  if (preserve_mode || owner_only_0600) {
    const mode_t final_mode = preserve_mode ? existing_mode : 0600;
    if (::fchmod(fd, final_mode) != 0) {
      ::close(fd);
      ::unlink(tmp_path.c_str());
      return Error::make(ErrorDomain::Io, "CHMOD_FAILED", "Failed to set permissions on temp file");
    }
  }
  ::fsync(fd);
  ::close(fd);

  if (::rename(tmp_path.c_str(), target_path.c_str()) != 0) {
    ::unlink(tmp_path.c_str());
    return Error::make(ErrorDomain::Io, "ATOMIC_RENAME_FAILED", "rename() failed");
  }
  if (target_path.has_parent_path()) {
    const int dfd = ::open(target_path.parent_path().c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (dfd >= 0) {
      ::fsync(dfd);
      ::close(dfd);
    }
  }
  return Result<void>::success();
#endif
}

// ---- Protocol B: SessionWriteLease ----

struct SessionWriteLease::Impl {
#if defined(_WIN32)
  HANDLE sem = nullptr;
#else
  int fd = -1;
#endif
  bool held = false;

  ~Impl() { release(); }
  void release() noexcept {
    if (!held) return;
    held = false;
#if defined(_WIN32)
    if (sem) {
      ReleaseSemaphore(sem, 1, nullptr);
      CloseHandle(sem);
      sem = nullptr;
    }
#else
    if (fd >= 0) {
      ::flock(fd, LOCK_UN);
      ::close(fd);
      fd = -1;
    }
#endif
  }
};

SessionWriteLease::SessionWriteLease() = default;
SessionWriteLease::~SessionWriteLease() = default;
SessionWriteLease::SessionWriteLease(SessionWriteLease&&) noexcept = default;
SessionWriteLease& SessionWriteLease::operator=(SessionWriteLease&&) noexcept = default;

void SessionWriteLease::release() noexcept {
  if (impl_) impl_->release();
}

bool SessionWriteLease::held() const noexcept {
  return impl_ && impl_->held;
}

Result<SessionWriteLease> SessionWriteLease::tryAcquire(const std::filesystem::path& session_dir) {
  std::error_code ec;
  std::filesystem::create_directories(toNativeLongPath(session_dir), ec);
  const auto clean_dir = stripNativeLongPathPrefix(session_dir);
  const auto lock_file = std::filesystem::absolute(clean_dir / "session.lock", ec).lexically_normal().make_preferred();

  SessionWriteLease lease;
  lease.impl_ = std::make_unique<Impl>();

#if defined(_WIN32)
  // Windows 使用命名内核信号量，绝不创建 session.lock 文件
  const std::string resolved_utf8 = toLowerUnicodeUtf8(lock_file.wstring());
  const std::string digest = crypto::sha256Hex(resolved_utf8);
  const std::wstring sem_name = utf::utf8ToWide("Local\\dsh-session-lock-" + digest);

  HANDLE sem = CreateSemaphoreW(nullptr, 1, 1, sem_name.c_str());
  if (!sem) {
    return Error::make(ErrorDomain::LockContention, "SESSION_LEASE_FAILED",
                       "CreateSemaphoreW failed (win32=" + std::to_string(GetLastError()) + ")");
  }
  const DWORD wait = WaitForSingleObject(sem, 0);
  if (wait != WAIT_OBJECT_0) {
    CloseHandle(sem);
    return Error::make(ErrorDomain::LockContention, "SESSION_LOCKED",
                       "Session is currently owned by another active writer", true);
  }
  lease.impl_->sem = sem;
  lease.impl_->held = true;
  return lease;
#else
  // Linux flock(LOCK_EX|LOCK_NB) + (st_dev, st_ino) 防 unlink 竞态
  for (int attempt = 0; attempt < 4; ++attempt) {
    const int fd = ::open(lock_file.c_str(), O_CREAT | O_RDWR | O_CLOEXEC, 0600);
    if (fd < 0) {
      return Error::make(ErrorDomain::LockContention, "SESSION_LEASE_FAILED",
                         "Failed to open session.lock");
    }
    if (::flock(fd, LOCK_EX | LOCK_NB) != 0) {
      ::close(fd);
      if (errno == EWOULDBLOCK || errno == EAGAIN) {
        return Error::make(ErrorDomain::LockContention, "SESSION_LOCKED",
                           "Session is currently owned by another active writer", true);
      }
      return Error::make(ErrorDomain::LockContention, "SESSION_LEASE_FAILED",
                         "flock(session.lock) failed");
    }
    struct stat fd_st{};
    struct stat path_st{};
    if (::fstat(fd, &fd_st) == 0 && ::stat(lock_file.c_str(), &path_st) == 0 &&
        fd_st.st_dev == path_st.st_dev && fd_st.st_ino == path_st.st_ino) {
      lease.impl_->fd = fd;
      lease.impl_->held = true;
      return lease;
    }
    ::flock(fd, LOCK_UN);
    ::close(fd);
  }
  return Error::make(ErrorDomain::LockContention, "SESSION_LEASE_RACE",
                     "Failed to verify session.lock inode stability", true);
#endif
}

}  // namespace dsh::compat
