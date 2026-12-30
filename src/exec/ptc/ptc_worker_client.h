#pragma once

#include "exec/ptc/ptc_ipc_channel.h"

#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>

namespace dsh::exec {

struct PtcWorkerLaunchConfig {
  std::string executable_utf8;
  std::string session_id;
  std::string owner_key;
  bool ephemeral = false;
  size_t memory_limit_bytes = ptcwire::kVmMemoryLimitBytes;
  size_t max_message_bytes = ptcwire::kDefaultMaxFrameBytes;
  uint64_t job_memory_limit_bytes = 512ull * 1024ull * 1024ull;
};

// 宿主侧单个 PTC worker 子进程连接：独占两个管道句柄、一个 Job 对象（或进程组）与私有临时目录
class PtcWorkerClient {
public:
  PtcWorkerClient() = default;
  ~PtcWorkerClient();

  PtcWorkerClient(const PtcWorkerClient&) = delete;
  PtcWorkerClient& operator=(const PtcWorkerClient&) = delete;

  bool launch(const PtcWorkerLaunchConfig& cfg, std::string& error);
  bool send(const nlohmann::json& msg, std::string* error = nullptr);
  std::optional<nlohmann::json> popMessage(std::chrono::milliseconds max_wait);
  bool readerClosed() const noexcept;
  bool isProcessAlive();

  const std::string& tempDirUtf8() const noexcept { return temp_dir_utf8_; }
  const std::string& sessionId() const noexcept { return session_id_; }
  const std::string& ownerKey() const noexcept { return owner_key_; }

  // 立即强杀 worker 及其子进程，但不关闭管道句柄、不等待读线程（可从任意线程并发调用）
  void terminate();
  // 完整回收：优雅 shutdown -> grace 后强杀 -> 等待退出 -> join 读线程 -> 关句柄 -> 删除私有临时目录（幂等）
  void dispose(int grace_ms = 500);

private:
  void readerMain();
  void waitReaped() noexcept;

  std::string session_id_;
  std::string owner_key_;
  std::string temp_dir_utf8_;
  std::filesystem::path temp_dir_path_;
  bool owns_temp_dir_ = false;

#ifdef _WIN32
  void* process_handle_ = nullptr;  // HANDLE
  void* job_handle_ = nullptr;      // HANDLE
#else
  int pid_ = -1;
  bool reaped_ = false;
  int exit_code_ = 0;
#endif
  mutable std::mutex proc_mu_;

  std::unique_ptr<FramedPipe> pipe_;
  std::thread reader_thread_;
  mutable std::mutex q_mu_;
  std::condition_variable q_cv_;
  std::deque<nlohmann::json> queue_;
  bool eof_ = false;

  std::mutex dispose_mu_;
  bool cleaned_ = false;
};

}  // namespace dsh::exec