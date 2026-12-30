#pragma once

#include "exec/ptc/ptc_ipc_protocol.h"

#include <cstddef>
#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

#ifdef _WIN32
namespace dsh::exec {
using NativePipeHandle = void*;
inline constexpr NativePipeHandle kInvalidPipeHandle = nullptr;
}  // namespace dsh::exec
#else
namespace dsh::exec {
using NativePipeHandle = int;
inline constexpr NativePipeHandle kInvalidPipeHandle = -1;
}  // namespace dsh::exec
#endif

namespace dsh::exec {

// 关闭单个管道句柄（不负责进程/线程/Job 句柄）
void closePipeHandle(NativePipeHandle h) noexcept;

// 长度前缀 JSON 帧管道通道：4 字节小端长度 + UTF-8 JSON；读由单读者线程驱动，写可并发（内部写锁保护）
class FramedPipe {
public:
  enum class ReadResult { Ok, Closed, ProtocolError };

  FramedPipe(NativePipeHandle read_handle,
             NativePipeHandle write_handle,
             size_t max_frame_bytes = ptcwire::kDefaultMaxFrameBytes);
  ~FramedPipe();

  FramedPipe(const FramedPipe&) = delete;
  FramedPipe& operator=(const FramedPipe&) = delete;

  NativePipeHandle readHandle() const noexcept { return read_handle_; }
  NativePipeHandle writeHandle() const noexcept { return write_handle_; }

  bool writeMessage(const nlohmann::json& msg, std::string* error = nullptr);
  ReadResult readMessage(nlohmann::json& out, std::string* error = nullptr);

  // 主动关闭写端，使对端读循环立即收到 EOF
  void closeWrite() noexcept;

private:
  bool readExact(uint8_t* dst, size_t bytes) noexcept;
  bool writeExact(const uint8_t* src, size_t bytes) noexcept;

  NativePipeHandle read_handle_ = kInvalidPipeHandle;
  NativePipeHandle write_handle_ = kInvalidPipeHandle;
  size_t max_frame_bytes_ = ptcwire::kDefaultMaxFrameBytes;
  mutable std::mutex write_mu_;
};

#ifdef _WIN32
// 按上游 STARTUP_ENVIRONMENT_NAMES 仅保留 PATH/PATHEXT/SYSTEMROOT/WINDIR，并将 TEMP/TMP 指向 worker 私有目录；
// 绝不透传凭据、API key、DSH_* 或用户 profile 目录变量。返回按 key 排序的双 NUL 结尾宽字符环境块。
std::wstring buildCleanWorkerEnvironmentBlock(const std::wstring& private_temp_dir);
#else
std::vector<std::string> buildCleanWorkerEnvironmentVars(const std::string& private_temp_dir);
#endif

}  // namespace dsh::exec