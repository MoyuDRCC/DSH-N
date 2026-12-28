#pragma once

#include "compat/session_store.h"
#include "compat/session_flush_notifier.h"

#include "base/crypto.h"
#include "base/log.h"
#include "base/utf.h"
#include "compat/session_migration.h"
#include "compat/session_migration_internal.h"
#include "compat/zstd_frames.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <fstream>
#include <unordered_set>

#if defined(_WIN32)
#  include <malloc.h>
#  include <windows.h>
#else
#  include <fcntl.h>
#  include <sys/stat.h>
#  include <unistd.h>
#endif

namespace dsh::compat::session_store_detail {

inline Result<std::vector<uint8_t>> readAllBytes(const std::filesystem::path& raw_path) {
  const auto path = toNativeLongPath(raw_path);
  std::ifstream in(path, std::ios::binary | std::ios::ate);
  if (!in.is_open()) {
    return Error::make(ErrorDomain::Io, "FILE_NOT_FOUND",
                       "Failed to open session file: " + utf::wideToUtf8(raw_path.wstring()));
  }
  const auto sz = in.tellg();
  if (sz < 0) {
    return Error::make(ErrorDomain::Io, "STAT_FAILED", "Failed to determine file size");
  }
  std::vector<uint8_t> buf(static_cast<size_t>(sz));
  in.seekg(0, std::ios::beg);
  if (!buf.empty()) {
    in.read(reinterpret_cast<char*>(buf.data()), static_cast<std::streamsize>(buf.size()));
    if (!in) {
      return Error::make(ErrorDomain::Io, "READ_FAILED", "Failed to read session file");
    }
  }
  return buf;
}

inline Result<std::vector<uint8_t>> readPrefixBytes(const std::filesystem::path& raw_path, size_t max_bytes) {
  const auto path = toNativeLongPath(raw_path);
  std::ifstream in(path, std::ios::binary);
  if (!in.is_open()) {
    return Error::make(ErrorDomain::Io, "FILE_NOT_FOUND",
                       "Failed to open session file: " + utf::wideToUtf8(raw_path.wstring()));
  }
  std::vector<uint8_t> buf(max_bytes);
  in.read(reinterpret_cast<char*>(buf.data()), static_cast<std::streamsize>(max_bytes));
  const auto got = in.gcount();
  buf.resize(static_cast<size_t>(got < 0 ? 0 : got));
  return buf;
}

inline Result<void> appendBytesDurable(const std::filesystem::path& raw_path, std::string_view bytes) {
  const auto path = toNativeLongPath(raw_path);
  std::error_code size_ec;
  const auto original_size = std::filesystem::file_size(path, size_ec);
  // 写入中途失败时把文件截回原长度，避免残缺帧留在日志里（否则后续追加会拼出坏行）
  auto rollback = [&]() {
    std::error_code rec;
    if (!size_ec) {
      std::filesystem::resize_file(path, original_size, rec);
    } else {
      std::filesystem::remove(path, rec);
    }
  };
#if defined(_WIN32)
  HANDLE h = CreateFileW(path.c_str(), FILE_APPEND_DATA, FILE_SHARE_READ, nullptr,
                         OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (h == INVALID_HANDLE_VALUE) {
    return Error::make(ErrorDomain::Io, "APPEND_OPEN_FAILED", "Failed to open session log for append");
  }
  size_t done = 0;
  while (done < bytes.size()) {
    const DWORD chunk = static_cast<DWORD>(std::min<size_t>(bytes.size() - done, 1u << 24));
    DWORD written = 0;
    if (!WriteFile(h, bytes.data() + done, chunk, &written, nullptr)) {
      CloseHandle(h);
      rollback();
      return Error::make(ErrorDomain::Io, "APPEND_WRITE_FAILED", "Failed appending to session log");
    }
    done += written;
  }
  FlushFileBuffers(h);
  CloseHandle(h);
  return Result<void>::success();
#else
  const int fd = ::open(path.c_str(), O_CREAT | O_WRONLY | O_APPEND | O_CLOEXEC, 0600);
  if (fd < 0) {
    return Error::make(ErrorDomain::Io, "APPEND_OPEN_FAILED", "Failed to open session log for append");
  }
  size_t done = 0;
  while (done < bytes.size()) {
    const ssize_t n = ::write(fd, bytes.data() + done, bytes.size() - done);
    if (n <= 0) {
      ::close(fd);
      rollback();
      return Error::make(ErrorDomain::Io, "APPEND_WRITE_FAILED", "Failed appending to session log");
    }
    done += static_cast<size_t>(n);
  }
  ::fsync(fd);
  ::close(fd);
  return Result<void>::success();
#endif
}

inline Result<void> truncateFileTo(const std::filesystem::path& raw_path, size_t new_size) {
  std::error_code ec;
  std::filesystem::resize_file(toNativeLongPath(raw_path), new_size, ec);
  if (ec) {
    return Error::make(ErrorDomain::Io, "TRUNCATE_FAILED", "Failed truncating torn tail: " + ec.message());
  }
  return Result<void>::success();
}

inline int64_t fileTimeToMs(std::filesystem::file_time_type ft) {
  const auto sys = std::chrono::time_point_cast<std::chrono::milliseconds>(
      ft - std::filesystem::file_time_type::clock::now() + std::chrono::system_clock::now());
  return sys.time_since_epoch().count();
}

// opaque 变更令牌：文件身份 + 大小 + 纳秒写/变更时间，仅比较、不落盘。
inline std::string fileRevisionOpaque(const std::filesystem::path& raw_path) {
  const auto path = toNativeLongPath(raw_path);
#if defined(_WIN32)
  HANDLE h = CreateFileW(path.c_str(), FILE_READ_ATTRIBUTES,
                         FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                         nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
  if (h == INVALID_HANDLE_VALUE) return {};
  BY_HANDLE_FILE_INFORMATION basic{};
  const bool ok = GetFileInformationByHandle(h, &basic) != 0;
  CloseHandle(h);
  if (!ok) return {};
  const uint64_t dev = static_cast<uint64_t>(basic.dwVolumeSerialNumber);
  const uint64_t ino = (static_cast<uint64_t>(basic.nFileIndexHigh) << 32) | basic.nFileIndexLow;
  const uint64_t size = (static_cast<uint64_t>(basic.nFileSizeHigh) << 32) | basic.nFileSizeLow;
  const uint64_t mtime_ns = (static_cast<uint64_t>(basic.ftLastWriteTime.dwHighDateTime) << 32 |
                             basic.ftLastWriteTime.dwLowDateTime) * 100ULL;
  const uint64_t ctime_ns = (static_cast<uint64_t>(basic.ftCreationTime.dwHighDateTime) << 32 |
                             basic.ftCreationTime.dwLowDateTime) * 100ULL;
  return std::to_string(dev) + ":" + std::to_string(ino) + ":" + std::to_string(size) + ":" +
         std::to_string(mtime_ns) + ":" + std::to_string(ctime_ns);
#else
  struct stat st{};
  if (::stat(path.c_str(), &st) != 0) return {};
  const uint64_t mtime_ns = static_cast<uint64_t>(st.st_mtim.tv_sec) * 1000000000ULL +
                            static_cast<uint64_t>(st.st_mtim.tv_nsec);
  const uint64_t ctime_ns = static_cast<uint64_t>(st.st_ctim.tv_sec) * 1000000000ULL +
                            static_cast<uint64_t>(st.st_ctim.tv_nsec);
  return std::to_string(static_cast<uint64_t>(st.st_dev)) + ":" +
         std::to_string(static_cast<uint64_t>(st.st_ino)) + ":" +
         std::to_string(static_cast<uint64_t>(st.st_size)) + ":" + std::to_string(mtime_ns) +
         ":" + std::to_string(ctime_ns);
#endif
}

struct LatestGenerationEntry {
  int version = 0;
  std::filesystem::path path;
  uint64_t file_bytes = 0;
  int64_t modified_ms = 0;
  bool has_stat = false;
};

inline std::optional<LatestGenerationEntry> findLatestGenerationInDir(
    const std::filesystem::path& raw_dir) {
  std::error_code ec;
  const auto dir = toNativeLongPath(raw_dir);
  if (!std::filesystem::is_directory(dir, ec)) return std::nullopt;

  std::optional<LatestGenerationEntry> best;
  for (const auto& entry : std::filesystem::directory_iterator(dir, ec)) {
    if (!entry.is_regular_file(ec)) continue;
    const std::string name = utf::wideToUtf8(entry.path().filename().wstring());
    LogCompression comp = LogCompression::Zstd;
    auto ver = parseGenerationLogFilename(name, comp);
    if (!ver.has_value()) continue;
    if (!best.has_value() || *ver > best->version ||
        (*ver == best->version && comp == LogCompression::Zstd)) {
      LatestGenerationEntry cand;
      cand.version = *ver;
      cand.path = stripNativeLongPathPrefix(entry.path());
      std::error_code sec;
      const auto fsz = entry.file_size(sec);
      std::error_code tec;
      const auto fmt = entry.last_write_time(tec);
      if (!sec && !tec) {
        cand.file_bytes = fsz;
        cand.modified_ms = fileTimeToMs(fmt);
        cand.has_stat = true;
      }
      best = std::move(cand);
    }
  }
  return best;
}

inline Result<SessionSummary> readHeaderImpl(const std::filesystem::path& log_path,
                                      uint64_t cached_bytes,
                                      int64_t cached_mtime_ms,
                                      bool has_cached_stat) {
  std::error_code ec;
  const auto native_path = toNativeLongPath(log_path);
  const std::string fname = utf::wideToUtf8(log_path.filename().wstring());
  LogCompression comp = LogCompression::Zstd;
  auto phys_ver = parseGenerationLogFilename(fname, comp);
  if (!phys_ver.has_value()) {
    return Error::make(ErrorDomain::Format, "INVALID_LOG_FILENAME", "Non-canonical session log filename: " + fname);
  }

  std::string header_line;
  if (comp == LogCompression::Zstd) {
    // 首帧 Zstd Header 体积仅数百字节，先读 4 KB 前缀；仅在确实被 4 KB 截断时回退读完整文件
    auto prefix = readPrefixBytes(native_path, 4096);
    if (!prefix) return prefix.error();
    auto first = decompressFirstZstdFrame(prefix.value());
    if (!first && prefix.value().size() == 4096u && first.error().code == "ZSTD_TORN_HEADER_FRAME") {
      auto all = readAllBytes(native_path);
      if (!all) return all.error();
      first = decompressFirstZstdFrame(all.value());
    }
    if (!first) return first.error();
    header_line = std::move(first.value());
  } else {
    std::ifstream in(native_path, std::ios::binary);
    if (!in.is_open()) {
      return Error::make(ErrorDomain::Io, "FILE_NOT_FOUND", "Failed to open session log");
    }
    std::getline(in, header_line);
  }

  auto parsed = SessionStore::parseHeaderLine(header_line);
  if (!parsed) return parsed.error();

  SessionSummary s;
  s.header = std::move(parsed.value());
  s.log_path = stripNativeLongPathPrefix(log_path);
  s.physical_version = *phys_ver;
  if (has_cached_stat) {
    s.file_bytes = cached_bytes;
    s.modified_ms = cached_mtime_ms;
  } else {
    s.file_bytes = std::filesystem::file_size(native_path, ec);
    if (auto mt = std::filesystem::last_write_time(native_path, ec); !ec) {
      s.modified_ms = fileTimeToMs(mt);
    }
  }
  return s;
}

}  // namespace dsh::compat::session_store_detail

namespace dsh::compat {

// 进程内会话写占用令牌；析构自动从共享表移除，保证删除预留与写入互斥。
struct SessionWriteClaim {
  std::shared_ptr<SessionStoreSharedState> shared;
  std::string session_id;
  ~SessionWriteClaim();
};

// 同一 SessionStore 实例共享的运行时状态：通知合并器 + 进程内写占用表，均不落盘。
struct SessionStoreSharedState {
  SessionFlushNotifier notifier;

  std::shared_ptr<SessionWriteClaim> tryClaim(
      const std::string& session_id, const std::shared_ptr<SessionStoreSharedState>& self) {
    std::scoped_lock lk(claims_mu);
    if (!active_claims.insert(session_id).second) return nullptr;
    auto claim = std::make_shared<SessionWriteClaim>();
    claim->shared = self;
    claim->session_id = session_id;
    return claim;
  }

  void releaseClaim(const std::string& session_id) {
    std::scoped_lock lk(claims_mu);
    active_claims.erase(session_id);
  }

  bool isClaimed(const std::string& session_id) const {
    std::scoped_lock lk(claims_mu);
    return active_claims.contains(session_id);
  }

  mutable std::mutex claims_mu;
  std::unordered_set<std::string> active_claims;
};

inline SessionWriteClaim::~SessionWriteClaim() {
  if (shared) shared->releaseClaim(session_id);
}

}  // namespace dsh::compat
