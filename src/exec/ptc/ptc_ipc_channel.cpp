#include "exec/ptc/ptc_ipc_channel.h"

#include <algorithm>
#include <cstring>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <cerrno>
#include <cstdlib>
#include <unistd.h>
#endif

namespace dsh::exec {

void closePipeHandle(NativePipeHandle h) noexcept {
#ifdef _WIN32
  if (h != kInvalidPipeHandle && h != nullptr) CloseHandle(static_cast<HANDLE>(h));
#else
  if (h >= 0) ::close(h);
#endif
}

FramedPipe::FramedPipe(NativePipeHandle read_handle,
                       NativePipeHandle write_handle,
                       size_t max_frame_bytes)
    : read_handle_(read_handle), write_handle_(write_handle), max_frame_bytes_(max_frame_bytes) {}

FramedPipe::~FramedPipe() {
  closeWrite();
  NativePipeHandle rh = read_handle_;
  read_handle_ = kInvalidPipeHandle;
  closePipeHandle(rh);
}

void FramedPipe::closeWrite() noexcept {
  std::scoped_lock lk(write_mu_);
  NativePipeHandle wh = write_handle_;
  write_handle_ = kInvalidPipeHandle;
  closePipeHandle(wh);
}

bool FramedPipe::readExact(uint8_t* dst, size_t bytes) noexcept {
  size_t offset = 0;
  while (offset < bytes) {
    if (read_handle_ == kInvalidPipeHandle) return false;
#ifdef _WIN32
    DWORD got = 0;
    const DWORD chunk = static_cast<DWORD>(std::min<size_t>(bytes - offset, 0x7fffffffu));
    if (!ReadFile(static_cast<HANDLE>(read_handle_), dst + offset, chunk, &got, nullptr) || got == 0) {
      return false;
    }
    offset += got;
#else
    const ssize_t n = ::read(read_handle_, dst + offset, bytes - offset);
    if (n < 0 && errno == EINTR) continue;
    if (n <= 0) return false;
    offset += static_cast<size_t>(n);
#endif
  }
  return true;
}

bool FramedPipe::writeExact(const uint8_t* src, size_t bytes) noexcept {
  size_t offset = 0;
  while (offset < bytes) {
    if (write_handle_ == kInvalidPipeHandle) return false;
#ifdef _WIN32
    DWORD written = 0;
    const DWORD chunk = static_cast<DWORD>(std::min<size_t>(bytes - offset, 0x7fffffffu));
    if (!WriteFile(static_cast<HANDLE>(write_handle_), src + offset, chunk, &written, nullptr) || written == 0) {
      return false;
    }
    offset += written;
#else
    const ssize_t n = ::write(write_handle_, src + offset, bytes - offset);
    if (n < 0 && errno == EINTR) continue;
    if (n <= 0) return false;
    offset += static_cast<size_t>(n);
#endif
  }
  return true;
}

bool FramedPipe::writeMessage(const nlohmann::json& msg, std::string* error) {
  std::string payload;
  try {
    payload = msg.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
  } catch (const std::exception& ex) {
    if (error) *error = std::string("frame serialize failed: ") + ex.what();
    return false;
  }
  if (payload.empty() || payload.size() > max_frame_bytes_) {
    if (error) *error = "frame size exceeds maxMessageBytes";
    return false;
  }
  const uint32_t len = static_cast<uint32_t>(payload.size());
  const uint8_t header[4] = {static_cast<uint8_t>(len & 0xffu),
                             static_cast<uint8_t>((len >> 8) & 0xffu),
                             static_cast<uint8_t>((len >> 16) & 0xffu),
                             static_cast<uint8_t>((len >> 24) & 0xffu)};
  std::scoped_lock lk(write_mu_);
  if (!writeExact(header, sizeof(header)) || !writeExact(reinterpret_cast<const uint8_t*>(payload.data()), len)) {
    if (error) *error = "pipe write failed";
    return false;
  }
  return true;
}

FramedPipe::ReadResult FramedPipe::readMessage(nlohmann::json& out, std::string* error) {
  uint8_t header[4] = {0, 0, 0, 0};
  if (!readExact(header, sizeof(header))) {
    if (error) *error = "pipe closed";
    return ReadResult::Closed;
  }
  const uint32_t len = static_cast<uint32_t>(header[0]) |
                       (static_cast<uint32_t>(header[1]) << 8) |
                       (static_cast<uint32_t>(header[2]) << 16) |
                       (static_cast<uint32_t>(header[3]) << 24);
  if (len == 0 || len > max_frame_bytes_) {
    if (error) *error = "invalid frame length";
    return ReadResult::ProtocolError;
  }
  std::string body;
  try {
    body.resize(len);
  } catch (...) {
    if (error) *error = "frame allocation failed";
    return ReadResult::ProtocolError;
  }
  if (!readExact(reinterpret_cast<uint8_t*>(body.data()), len)) {
    if (error) *error = "pipe closed mid-frame";
    return ReadResult::Closed;
  }
  try {
    out = nlohmann::json::parse(body);
  } catch (const std::exception& ex) {
    if (error) *error = std::string("invalid JSON frame: ") + ex.what();
    return ReadResult::ProtocolError;
  }
  if (!out.is_object()) {
    if (error) *error = "frame root must be an object";
    return ReadResult::ProtocolError;
  }
  return ReadResult::Ok;
}

#ifdef _WIN32
namespace {

std::wstring readHostEnv(const wchar_t* name) {
  wchar_t buf[4096] = {};
  const DWORD n = GetEnvironmentVariableW(name, buf, 4096);
  if (n == 0 || n >= 4096) return {};
  return std::wstring(buf, n);
}

}  // namespace

std::wstring buildCleanWorkerEnvironmentBlock(const std::wstring& private_temp_dir) {
  std::vector<std::pair<std::wstring, std::wstring>> vars;
  for (const wchar_t* key : {L"PATH", L"PATHEXT", L"SYSTEMROOT", L"WINDIR"}) {
    const std::wstring val = readHostEnv(key);
    if (!val.empty()) vars.emplace_back(key, val);
  }
  vars.emplace_back(L"TEMP", private_temp_dir);
  vars.emplace_back(L"TMP", private_temp_dir);
  std::sort(vars.begin(), vars.end(), [](const auto& a, const auto& b) {
    return _wcsicmp(a.first.c_str(), b.first.c_str()) < 0;
  });
  std::wstring out;
  for (const auto& [k, v] : vars) {
    out.append(k);
    out.push_back(L'=');
    out.append(v);
    out.push_back(L'\0');
  }
  out.push_back(L'\0');
  return out;
}
#else
std::vector<std::string> buildCleanWorkerEnvironmentVars(const std::string& private_temp_dir) {
  std::vector<std::string> out;
  const char* path = std::getenv("PATH");
  if (path && *path) out.push_back(std::string("PATH=") + path);
  out.push_back("TEMP=" + private_temp_dir);
  out.push_back("TMP=" + private_temp_dir);
  out.push_back("TMPDIR=" + private_temp_dir);
  return out;
}
#endif

}  // namespace dsh::exec