#pragma once

#include "base/event_bus.h"

#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace dsh::compat {

// 会话持久化变更通知合并器：200ms 窗口（≤5Hz）按会话去重后派发，运行时结构不落盘。
class SessionFlushNotifier {
public:
  using Listener = std::function<void(const std::vector<std::string>&)>;

  SessionFlushNotifier() = default;
  ~SessionFlushNotifier();
  SessionFlushNotifier(const SessionFlushNotifier&) = delete;
  SessionFlushNotifier& operator=(const SessionFlushNotifier&) = delete;

  // 注册监听者；无监听者时不开启窗口也不启动线程。
  uint64_t addListener(Listener listener);
  void removeListener(uint64_t id) noexcept;
  // 记录一个会话的持久化表示发生变化；同一窗口内去重，首次挂起开启 200ms 固定窗口。
  void notify(std::string_view session_id);
  // 立即派发当前挂起集合并清空窗口。
  void drain();
  // 停止后台线程并派发剩余挂起集合；之后 notify 不再生效。
  void shutdown() noexcept;

private:
  void run();
  void dispatchPendingLocked(std::vector<Listener>& out_listeners, std::vector<std::string>& out_ids);

  mutable std::mutex mu_;
  std::condition_variable cv_;
  std::thread worker_;
  bool worker_started_ = false;
  bool stopping_ = false;
  std::unordered_map<uint64_t, Listener> listeners_;
  uint64_t next_id_ = 1;
  std::vector<std::string> pending_;
  std::unordered_set<std::string> pending_set_;
  bool window_open_ = false;
  std::chrono::steady_clock::time_point window_deadline_{};
};

}  // namespace dsh::compat
