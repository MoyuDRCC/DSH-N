#pragma once

#include <condition_variable>
#include <cstdint>
#include <functional>
#include <mutex>
#include <stop_token>
#include <string>
#include <string_view>

namespace dsh::agent {

// 跨世界统一文件观测指纹（由 LocalWorld 本机 stat 或 SshWorld SFTP stat 在锁外采集）
struct WorldFileStamp {
  bool exists = false;
  bool is_dir = false;
  uint64_t size_bytes = 0;
  int64_t mtime_ticks = 0;
  uint64_t content_hash = 0;
  bool has_hash = false;

  bool matches(const WorldFileStamp& other) const noexcept {
    if (exists != other.exists || is_dir != other.is_dir) return false;
    if (!exists) return true;
    if (size_bytes != other.size_bytes) return false;
    if (has_hash && other.has_hash) return content_hash == other.content_hash;
    return mtime_ticks == other.mtime_ticks;
  }
};

// 线程安全有界字节环形流缓冲区（支持多消费者按累计字节游标增量读取）
class RingStreamBuffer {
public:
  explicit RingStreamBuffer(size_t capacity = 2u * 1024u * 1024u);

  void append(std::string_view chunk);
  std::string readDelta(uint64_t& cursor) const;
  std::string readAll() const;
  // 只读最后 max_bytes（按 UTF-8 边界裁剪），不推进游标。
  std::string readTail(size_t max_bytes) const;
  uint64_t totalWritten() const noexcept;

private:
  mutable std::mutex mu_;
  size_t cap_;
  std::string buf_;
  uint64_t base_offset_ = 0;
};

// 跨平台 / 跨世界受控进程句柄（本地沙箱进程与 SSH Exec 远程通道共享统一契约）
class ManagedProcess {
public:
  explicit ManagedProcess(size_t ring_cap = 2u * 1024u * 1024u)
      : stdout_buf_(ring_cap), stderr_buf_(ring_cap) {}
  virtual ~ManagedProcess() = default;

  virtual bool isRunning() const = 0;
  virtual bool waitForExit(int64_t timeout_ms, std::stop_token stop) = 0;
  virtual void terminateTree() = 0;
  virtual int exitCode() const = 0;

  RingStreamBuffer& stdoutBuffer() noexcept { return stdout_buf_; }
  RingStreamBuffer& stderrBuffer() noexcept { return stderr_buf_; }
  const RingStreamBuffer& stdoutBuffer() const noexcept { return stdout_buf_; }
  const RingStreamBuffer& stderrBuffer() const noexcept { return stderr_buf_; }

  void setOnExitCallback(std::function<void(int exit_code)> cb);

protected:
  void notifyExited(int exit_code);

  RingStreamBuffer stdout_buf_;
  RingStreamBuffer stderr_buf_;
  mutable std::mutex exit_mu_;
  std::condition_variable exit_cv_;
  bool exited_ = false;
  int exit_code_ = -1;
  std::function<void(int)> on_exit_cb_;
};

// 跨世界交互式伪终端会话抽象（支持本地 ConPTY/openpty 与远程 SSH PTY 通道）
class IWorldPtySession {
public:
  using DataCallback = std::function<void(std::string_view bytes)>;
  using ExitCallback = std::function<void(int exit_code)>;

  virtual ~IWorldPtySession() = default;
  virtual bool writeInput(std::string_view data) = 0;
  virtual void resize(int cols, int rows) = 0;
  virtual void close() = 0;
  virtual bool isRunning() const = 0;
};

}  // namespace dsh::agent
