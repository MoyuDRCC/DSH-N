#pragma once

#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <deque>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

namespace dsh {

// 轻量工作线程池：支持优雅排空停机与无锁开销投递
class ThreadPool {
public:
  explicit ThreadPool(size_t worker_count = 0);
  ~ThreadPool();

  ThreadPool(const ThreadPool&) = delete;
  ThreadPool& operator=(const ThreadPool&) = delete;

  void post(std::function<void()> task);

  template <typename Fn>
  auto submit(Fn&& fn) -> std::future<decltype(fn())> {
    using R = decltype(fn());
    auto pkg = std::make_shared<std::packaged_task<R()>>(std::forward<Fn>(fn));
    auto fut = pkg->get_future();
    post([pkg = std::move(pkg)]() { (*pkg)(); });
    return fut;
  }

  void shutdown();
  size_t workerCount() const noexcept { return workers_.size(); }

private:
  void workerLoop();

  std::mutex mu_;
  std::condition_variable cv_;
  std::deque<std::function<void()>> queue_;
  std::vector<std::thread> workers_;
  bool stopping_ = false;
};

// 逻辑串行域（类 asio::strand）：保证投递到同一 Strand 的任务严格 FIFO 串行执行，
// 允许每个 Session / AgentLoop 无需在业务代码内到处加锁。
class SerialStrand : public std::enable_shared_from_this<SerialStrand> {
public:
  static std::shared_ptr<SerialStrand> create(ThreadPool& pool) {
    return std::shared_ptr<SerialStrand>(new SerialStrand(pool));
  }

  void post(std::function<void()> task);

private:
  explicit SerialStrand(ThreadPool& pool) noexcept : pool_(pool) {}
  void scheduleNext();

  ThreadPool& pool_;
  std::mutex mu_;
  std::deque<std::function<void()>> pending_;
  bool running_ = false;
};

// 双线程池物理隔离：
// - globalAgentControlPool 仅承载会话与异步子代理的 SerialStrand 控制面状态机；
// - globalToolWorkerPool 独立承载工具阻塞 IO 与并发批次执行，根绝嵌套饥饿死锁。
ThreadPool& globalAgentControlPool();
ThreadPool& globalToolWorkerPool();

}  // namespace dsh
