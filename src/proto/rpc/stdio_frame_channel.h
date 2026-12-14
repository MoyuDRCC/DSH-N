#pragma once

#include "base/result.h"

#include <atomic>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>

namespace dsh::proto::rpc {

// 原生无 CRT 缓冲、可中断的 Stdio 帧通道：
// - 默认采用换行符分隔 JSON-RPC 2.0 (NDJSON)，自动兼容入站 Content-Length 头；
// - Linux 通过 poll(STDIN_FILENO, eventfd) 实现即时中断唤醒；
// - Windows 通过 ReadFile/WriteFile + CancelSynchronousIo 规避 std::cin 阻塞死锁。
class StdioFrameChannel {
public:
  using ReadOverride = std::function<std::string()>;
  using WriteOverride = std::function<bool(std::string_view)>;
  using CloseOverride = std::function<void()>;

  StdioFrameChannel();
  explicit StdioFrameChannel(WriteOverride custom_writer);
  StdioFrameChannel(ReadOverride custom_reader,
                    WriteOverride custom_writer,
                    CloseOverride custom_closer = nullptr);
  ~StdioFrameChannel();

  StdioFrameChannel(const StdioFrameChannel&) = delete;
  StdioFrameChannel& operator=(const StdioFrameChannel&) = delete;

  // 在进入 --profile sdk / acp / --json 前硬化当前进程标准流：
  // 设置二进制模式并清除 Windows STD_INPUT_HANDLE / STD_OUTPUT_HANDLE 的可继承标志
  static void hardenProcessStdioForRpc() noexcept;

  // 阻塞读取下一条完整 JSON 帧（不含末尾换行）；EOF 或调用 close() 后返回 std::nullopt
  std::optional<std::string> readFrame();

  // 原子写入单条完整 JSON 帧（内部自动补换行或按对端协议追加 Content-Length 头）
  Result<void> writeFrame(std::string_view json_payload);

  // 主动关闭并唤醒阻塞中的 readFrame()
  void close() noexcept;
  bool isClosed() const noexcept { return closed_.load(std::memory_order_acquire); }

private:
  std::optional<std::string> tryExtractBufferedFrame();
  bool readMoreIntoBuffer();

  ReadOverride custom_reader_;
  WriteOverride custom_writer_;
  CloseOverride custom_closer_;
  std::atomic<bool> closed_{false};
  std::atomic<bool> use_content_length_out_{false};
  std::string read_buf_;
  std::mutex write_io_mu_;

#ifdef _WIN32
  std::mutex reader_thread_mu_;
  void* reader_thread_handle_ = nullptr;
#else
  int stop_fd_read_ = -1;
  int stop_fd_write_ = -1;
#endif
};

}  // namespace dsh::proto::rpc
