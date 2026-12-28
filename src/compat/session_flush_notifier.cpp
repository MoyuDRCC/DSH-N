#include "compat/session_flush_notifier.h"

#include "base/log.h"

#include <algorithm>

namespace dsh::compat {

namespace {
constexpr auto kFlushCoalesceWindow = std::chrono::milliseconds(200);
}  // namespace

SessionFlushNotifier::~SessionFlushNotifier() {
  shutdown();
}

uint64_t SessionFlushNotifier::addListener(Listener listener) {
  if (!listener) return 0;
  std::scoped_lock lk(mu_);
  const uint64_t id = next_id_++;
  listeners_.emplace(id, std::move(listener));
  return id;
}

void SessionFlushNotifier::removeListener(uint64_t id) noexcept {
  if (id == 0) return;
  std::scoped_lock lk(mu_);
  listeners_.erase(id);
}

void SessionFlushNotifier::notify(std::string_view session_id) {
  if (session_id.empty()) return;
  std::unique_lock lk(mu_);
  if (stopping_ || listeners_.empty()) return;
  const std::string id(session_id);
  if (!pending_set_.insert(id).second) return;
  if (pending_.empty()) {
    // 首个挂起事件开启固定窗口，后续事件加入同一窗口且不重置截止点。
    window_open_ = true;
    window_deadline_ = std::chrono::steady_clock::now() + kFlushCoalesceWindow;
  }
  pending_.push_back(id);
  if (!worker_started_) {
    worker_started_ = true;
    worker_ = std::thread([this]() { run(); });
  }
  cv_.notify_one();
}

void SessionFlushNotifier::dispatchPendingLocked(std::vector<Listener>& out_listeners,
                                                  std::vector<std::string>& out_ids) {
  out_ids.swap(pending_);
  pending_set_.clear();
  window_open_ = false;
  out_listeners.reserve(listeners_.size());
  for (const auto& [_, listener] : listeners_) out_listeners.push_back(listener);
}

void SessionFlushNotifier::drain() {
  std::vector<Listener> listeners;
  std::vector<std::string> ids;
  {
    std::scoped_lock lk(mu_);
    if (pending_.empty()) return;
    dispatchPendingLocked(listeners, ids);
  }
  cv_.notify_all();
  for (const auto& listener : listeners) {
    try {
      listener(ids);
    } catch (const std::exception& ex) {
      DSH_LOG_WARN("compat", std::string("session flush listener failed: ") + ex.what());
    } catch (...) {
      DSH_LOG_WARN("compat", "session flush listener failed");
    }
  }
}

void SessionFlushNotifier::shutdown() noexcept {
  {
    std::scoped_lock lk(mu_);
    stopping_ = true;
  }
  cv_.notify_all();
  if (worker_.joinable()) {
    if (worker_.get_id() == std::this_thread::get_id()) {
      worker_.detach();
    } else {
      worker_.join();
    }
  }
  // 析构前同步派发尚未发出的通知。
  std::vector<Listener> listeners;
  std::vector<std::string> ids;
  {
    std::scoped_lock lk(mu_);
    if (pending_.empty()) return;
    dispatchPendingLocked(listeners, ids);
  }
  for (const auto& listener : listeners) {
    try {
      listener(ids);
    } catch (...) {
    }
  }
}

void SessionFlushNotifier::run() {
  for (;;) {
    std::vector<Listener> listeners;
    std::vector<std::string> ids;
    {
      std::unique_lock lk(mu_);
      cv_.wait(lk, [&]() { return stopping_ || !pending_.empty(); });
      if (stopping_) return;
      while (!pending_.empty() && !stopping_) {
        if (cv_.wait_until(lk, window_deadline_, [&]() { return stopping_ || pending_.empty(); })) {
          break;
        }
        if (std::chrono::steady_clock::now() < window_deadline_) continue;
        break;
      }
      if (stopping_ || pending_.empty()) continue;
      dispatchPendingLocked(listeners, ids);
    }
    for (const auto& listener : listeners) {
      try {
        listener(ids);
      } catch (const std::exception& ex) {
        DSH_LOG_WARN("compat", std::string("session flush listener failed: ") + ex.what());
      } catch (...) {
        DSH_LOG_WARN("compat", "session flush listener failed");
      }
    }
  }
}

}  // namespace dsh::compat
