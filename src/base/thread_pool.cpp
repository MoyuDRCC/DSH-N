#include "base/thread_pool.h"

#include <algorithm>

namespace dsh {

ThreadPool::ThreadPool(size_t worker_count) {
  if (worker_count == 0) {
    const unsigned hw = std::thread::hardware_concurrency();
    worker_count = std::clamp<size_t>(hw > 0 ? hw : 4, 2, 8);
  }
  workers_.reserve(worker_count);
  for (size_t i = 0; i < worker_count; ++i) {
    workers_.emplace_back([this]() { workerLoop(); });
  }
}

ThreadPool::~ThreadPool() {
  shutdown();
}

void ThreadPool::post(std::function<void()> task) {
  if (!task) return;
  {
    std::scoped_lock lk(mu_);
    if (stopping_) return;
    queue_.push_back(std::move(task));
  }
  cv_.notify_one();
}

void ThreadPool::shutdown() {
  {
    std::scoped_lock lk(mu_);
    if (stopping_) return;
    stopping_ = true;
  }
  cv_.notify_all();
  for (auto& t : workers_) {
    if (t.joinable()) t.join();
  }
  workers_.clear();
}

void ThreadPool::workerLoop() {
  while (true) {
    std::function<void()> task;
    {
      std::unique_lock lk(mu_);
      cv_.wait(lk, [this]() { return stopping_ || !queue_.empty(); });
      if (stopping_ && queue_.empty()) return;
      task = std::move(queue_.front());
      queue_.pop_front();
    }
    task();
  }
}

void SerialStrand::post(std::function<void()> task) {
  if (!task) return;
  bool should_schedule = false;
  {
    std::scoped_lock lk(mu_);
    pending_.push_back(std::move(task));
    if (!running_) {
      running_ = true;
      should_schedule = true;
    }
  }
  if (should_schedule) {
    scheduleNext();
  }
}

void SerialStrand::scheduleNext() {
  auto self = shared_from_this();
  pool_.post([self = std::move(self)]() {
    while (true) {
      std::function<void()> task;
      {
        std::scoped_lock lk(self->mu_);
        if (self->pending_.empty()) {
          self->running_ = false;
          return;
        }
        task = std::move(self->pending_.front());
        self->pending_.pop_front();
      }
      task();
    }
  });
}

ThreadPool& globalAgentControlPool() {
  const unsigned hw = std::thread::hardware_concurrency();
  static ThreadPool pool(std::clamp<size_t>(hw > 0 ? hw : 4, 4, 16));
  return pool;
}

ThreadPool& globalToolWorkerPool() {
  const unsigned hw = std::thread::hardware_concurrency();
  static ThreadPool pool(std::clamp<size_t>(hw > 0 ? hw * 2 : 12, 12, 32));
  return pool;
}

}  // namespace dsh
