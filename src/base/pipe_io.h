#pragma once

#include <atomic>
#include <cstdint>
#include <stop_token>
#include <string_view>

namespace dsh::pipe_io {

// 有界异步管道写入结果分类
enum class PipeWriteStatus : uint8_t {
  Ok = 0,
  Cancelled,
  Timeout,
  Error,
};

#ifdef _WIN32
// 创建带父端异步重叠写标志的命名管道（子端读句柄可继承，父端写句柄不可继承），防止卡死子进程写满管道后永久阻塞 WriteFile
bool createWinOverlappedStdinPipe(void** out_child_read,
                                  void** out_parent_write,
                                  std::string_view tag);

// 对 Windows 重叠写句柄执行有界超时与可取消分片写入（超时或取消时立即 CancelIoEx）
PipeWriteStatus writeWinPipeBounded(void* handle,
                                    std::string_view data,
                                    int64_t timeout_ms,
                                    std::stop_token stop = {},
                                    const std::atomic<bool>* abort_flag = nullptr);
#else
// 对非阻塞 POSIX 管道 fd 执行有界超时与可取消 poll(POLLOUT) 分片写入
PipeWriteStatus writePosixPipeBounded(int fd,
                                      std::string_view data,
                                      int64_t timeout_ms,
                                      std::stop_token stop = {},
                                      const std::atomic<bool>* abort_flag = nullptr);
#endif

}  // namespace dsh::pipe_io
