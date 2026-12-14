#include "exec/world/observed_files.h"

#include "base/utf.h"
#include "compat/paths.h"

#include <algorithm>
#include <cctype>
#include <fstream>

namespace dsh::exec {

ObservedFileTracker& ObservedFileTracker::shared() {
  static ObservedFileTracker instance;
  return instance;
}

std::string ObservedFileTracker::normalizeLocalKey(const std::filesystem::path& p) {
  std::string s = utf::wideToUtf8(p.lexically_normal().wstring());
  for (char& c : s) {
    if (c == '\\') c = '/';
#if defined(_WIN32)
    c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
#endif
  }
  return makeWorldKey("local", s);
}

std::string ObservedFileTracker::makeWorldKey(std::string_view world_id,
                                              std::string_view canonical_path) {
  std::string out;
  out.reserve(world_id.size() + 1 + canonical_path.size());
  out.append(world_id);
  out.push_back('\0');
  out.append(canonical_path);
  return out;
}

agent::WorldFileStamp ObservedFileTracker::captureLocalStamp(const std::filesystem::path& p) {
  agent::WorldFileStamp st;
  std::error_code ec;
  const auto native_p = compat::toNativeLongPath(p);
  if (!std::filesystem::exists(native_p, ec) || ec) {
    st.exists = false;
    return st;
  }
  st.exists = true;
  st.is_dir = std::filesystem::is_directory(native_p, ec);
  if (st.is_dir) {
    return st;
  }
  st.size_bytes = std::filesystem::file_size(native_p, ec);
  if (ec) st.size_bytes = 0;
  const auto ftime = std::filesystem::last_write_time(native_p, ec);
  if (!ec) {
    st.mtime_ticks = static_cast<int64_t>(ftime.time_since_epoch().count());
  }

  // 对 <= 8MB 的常规源码文件计算 64-bit FNV-1a 内容指纹
  if (st.size_bytes <= 8u * 1024u * 1024u) {
    std::ifstream in(native_p, std::ios::binary);
    if (in.is_open()) {
      uint64_t h = 14695981039346656037ull;
      char buf[8192];
      while (in.read(buf, sizeof(buf)) || in.gcount() > 0) {
        const auto n = static_cast<size_t>(in.gcount());
        for (size_t i = 0; i < n; ++i) {
          h ^= static_cast<uint8_t>(buf[i]);
          h *= 1099511628211ull;
        }
      }
      st.content_hash = h;
      st.has_hash = true;
    }
  }
  return st;
}

void ObservedFileTracker::recordObservation(std::string_view session_id,
                                            const std::filesystem::path& resolved_path) {
  if (session_id.empty()) return;
  const agent::WorldFileStamp stamp = captureLocalStamp(resolved_path);
  const std::string key = normalizeLocalKey(resolved_path);
  std::scoped_lock lk(mu_);
  by_session_[std::string(session_id)][key] = stamp;
}

Result<void> ObservedFileTracker::verifyForWrite(std::string_view session_id,
                                                 const std::filesystem::path& resolved_path) const {
  if (session_id.empty()) return Result<void>::success();
  const agent::WorldFileStamp disk = captureLocalStamp(resolved_path);
  if (!disk.exists) return Result<void>::success();

  const std::string key = normalizeLocalKey(resolved_path);
  const std::string disp = utf::wideToUtf8(resolved_path.wstring());
  std::scoped_lock lk(mu_);
  auto sit = by_session_.find(std::string(session_id));
  if (sit == by_session_.end()) {
    return Error::make(ErrorDomain::Tool, "FS_NOT_OBSERVED",
                       "Cannot overwrite existing file '" + disp +
                           "' without reading it first in this session. Call `read` first.");
  }
  auto fit = sit->second.find(key);
  if (fit == sit->second.end() || !fit->second.exists) {
    return Error::make(ErrorDomain::Tool, "FS_NOT_OBSERVED",
                       "Cannot overwrite existing file '" + disp +
                           "' without reading it first in this session. Call `read` first.");
  }
  if (!fit->second.matches(disk)) {
    return Error::make(ErrorDomain::Tool, "FS_MODIFIED_EXTERNALLY",
                       "File '" + disp +
                           "' has been modified since it was last read. Call `read` again before overwriting.");
  }
  return Result<void>::success();
}

Result<void> ObservedFileTracker::verifyForEdit(std::string_view session_id,
                                                const std::filesystem::path& resolved_path) const {
  if (session_id.empty()) return Result<void>::success();
  const agent::WorldFileStamp disk = captureLocalStamp(resolved_path);
  const std::string disp = utf::wideToUtf8(resolved_path.wstring());
  if (!disk.exists) {
    return Error::make(ErrorDomain::Io, "FILE_NOT_FOUND", "Cannot edit missing file: " + disp);
  }

  const std::string key = normalizeLocalKey(resolved_path);
  std::scoped_lock lk(mu_);
  auto sit = by_session_.find(std::string(session_id));
  if (sit == by_session_.end()) {
    return Error::make(ErrorDomain::Tool, "FS_NOT_OBSERVED",
                       "Editing '" + disp + "' requires reading it first in this session. Call `read` first.");
  }
  auto fit = sit->second.find(key);
  if (fit == sit->second.end()) {
    return Error::make(ErrorDomain::Tool, "FS_NOT_OBSERVED",
                       "Editing '" + disp + "' requires reading it first in this session. Call `read` first.");
  }
  if (!fit->second.exists || !fit->second.matches(disk)) {
    return Error::make(ErrorDomain::Tool, "FS_MODIFIED_EXTERNALLY",
                       "File '" + disp +
                           "' has changed on disk since last observation. Call `read` to inspect the latest contents.");
  }
  return Result<void>::success();
}

void ObservedFileTracker::recordWorldObservation(std::string_view session_id,
                                                 std::string_view world_id,
                                                 std::string_view canonical_path,
                                                 const agent::WorldFileStamp& stamp) {
  if (session_id.empty()) return;
  const std::string key = makeWorldKey(world_id, canonical_path);
  std::scoped_lock lk(mu_);
  by_session_[std::string(session_id)][key] = stamp;
}

Result<void> ObservedFileTracker::verifyWorldWrite(std::string_view session_id,
                                                   std::string_view world_id,
                                                   std::string_view canonical_path,
                                                   const agent::WorldFileStamp& current_stamp) const {
  if (session_id.empty() || !current_stamp.exists) return Result<void>::success();
  const std::string key = makeWorldKey(world_id, canonical_path);
  const std::string disp(canonical_path);
  std::scoped_lock lk(mu_);
  auto sit = by_session_.find(std::string(session_id));
  if (sit == by_session_.end()) {
    return Error::make(ErrorDomain::Tool, "FS_NOT_OBSERVED",
                       "Cannot overwrite existing remote file '" + disp +
                           "' without reading it first in this session.");
  }
  auto fit = sit->second.find(key);
  if (fit == sit->second.end() || !fit->second.exists) {
    return Error::make(ErrorDomain::Tool, "FS_NOT_OBSERVED",
                       "Cannot overwrite existing remote file '" + disp +
                           "' without reading it first in this session.");
  }
  if (!fit->second.matches(current_stamp)) {
    return Error::make(ErrorDomain::Tool, "FS_MODIFIED_EXTERNALLY",
                       "Remote file '" + disp +
                           "' has been modified externally since last read. Read it again before overwriting.");
  }
  return Result<void>::success();
}

Result<void> ObservedFileTracker::verifyWorldEdit(std::string_view session_id,
                                                  std::string_view world_id,
                                                  std::string_view canonical_path,
                                                  const agent::WorldFileStamp& current_stamp) const {
  if (session_id.empty()) return Result<void>::success();
  const std::string disp(canonical_path);
  if (!current_stamp.exists) {
    return Error::make(ErrorDomain::Io, "FILE_NOT_FOUND", "Cannot edit missing remote file: " + disp);
  }
  const std::string key = makeWorldKey(world_id, canonical_path);
  std::scoped_lock lk(mu_);
  auto sit = by_session_.find(std::string(session_id));
  if (sit == by_session_.end()) {
    return Error::make(ErrorDomain::Tool, "FS_NOT_OBSERVED",
                       "Editing remote file '" + disp + "' requires reading it first in this session.");
  }
  auto fit = sit->second.find(key);
  if (fit == sit->second.end() || !fit->second.exists) {
    return Error::make(ErrorDomain::Tool, "FS_NOT_OBSERVED",
                       "Editing remote file '" + disp + "' requires reading it first in this session.");
  }
  if (!fit->second.matches(current_stamp)) {
    return Error::make(ErrorDomain::Tool, "FS_MODIFIED_EXTERNALLY",
                       "Remote file '" + disp + "' has changed since last observation.");
  }
  return Result<void>::success();
}

void ObservedFileTracker::clearSession(std::string_view session_id) {
  std::scoped_lock lk(mu_);
  by_session_.erase(std::string(session_id));
}

}  // namespace dsh::exec
