#pragma once

#include <algorithm>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <typeindex>
#include <unordered_map>
#include <utility>
#include <vector>

namespace dsh {

// RAII 订阅句柄：析构或 reset() 时自动退订
class Subscription {
public:
  Subscription() noexcept = default;
  explicit Subscription(std::function<void()> unsubscribe) noexcept
      : unsubscribe_(std::move(unsubscribe)) {}
  ~Subscription() { reset(); }

  Subscription(const Subscription&) = delete;
  Subscription& operator=(const Subscription&) = delete;

  Subscription(Subscription&& other) noexcept
      : unsubscribe_(std::move(other.unsubscribe_)) {
    other.unsubscribe_ = nullptr;
  }
  Subscription& operator=(Subscription&& other) noexcept {
    if (this != &other) {
      reset();
      unsubscribe_ = std::move(other.unsubscribe_);
      other.unsubscribe_ = nullptr;
    }
    return *this;
  }

  void reset() noexcept {
    if (unsubscribe_) {
      auto fn = std::move(unsubscribe_);
      unsubscribe_ = nullptr;
      fn();
    }
  }

  explicit operator bool() const noexcept { return static_cast<bool>(unsubscribe_); }

private:
  std::function<void()> unsubscribe_;
};

// 编译期类型安全事件总线，支持 Broadcast / Serial / Waterfall 三种语义
class EventBus {
public:
  EventBus() : alive_(std::make_shared<bool>(true)) {}
  ~EventBus() {
    // 先在锁内摘除槽位并使 alive_ 过期，再在锁外析构槽位捕获对象：
    // 处理器析构可能触发其持有的 Subscription 退订，持锁析构会重入本锁（EDEADLK）
    std::unordered_map<std::type_index, std::vector<BroadcastEntry>> old_broadcast;
    std::unordered_map<std::type_index, std::vector<WaterfallEntry>> old_waterfall;
    {
      std::scoped_lock lk(mu_);
      if (alive_) *alive_ = false;
      old_broadcast.swap(broadcast_slots_);
      old_waterfall.swap(waterfall_slots_);
      alive_.reset();
    }
  }

  EventBus(const EventBus&) = delete;
  EventBus& operator=(const EventBus&) = delete;

  // Broadcast / Serial 订阅（同一事件按注册顺序投递）
  template <typename EventT>
  Subscription subscribe(std::function<void(const EventT&)> handler) {
    const uint64_t id = nextId();
    const std::type_index key(typeid(EventT));
    {
      std::scoped_lock lk(mu_);
      broadcast_slots_[key].push_back(BroadcastEntry{
          id, [h = std::move(handler)](const void* ev) { h(*static_cast<const EventT*>(ev)); }});
    }
    std::weak_ptr<bool> weak_alive = alive_;
    return Subscription([this, weak_alive, key, id]() {
      if (weak_alive.expired()) return;
      std::vector<BroadcastEntry> removed;
      {
        std::scoped_lock lk(mu_);
        auto it = broadcast_slots_.find(key);
        if (it == broadcast_slots_.end()) return;
        auto& vec = it->second;
        auto tail = std::remove_if(vec.begin(), vec.end(),
                                   [id](const BroadcastEntry& e) { return e.id == id; });
        removed.reserve(static_cast<size_t>(vec.end() - tail));
        for (auto m = tail; m != vec.end(); ++m) removed.push_back(std::move(*m));
        vec.erase(tail, vec.end());
      }
      // removed 在锁外析构：捕获对象析构若重入退订/订阅不会与 mu_ 死锁
    });
  }

  // 发布广播/串行事件（快照后无锁调用，允许回调内重入订阅/退订）
  template <typename EventT>
  void publish(const EventT& ev) const {
    std::vector<std::function<void(const void*)>> snapshot;
    {
      std::scoped_lock lk(mu_);
      auto it = broadcast_slots_.find(std::type_index(typeid(EventT)));
      if (it == broadcast_slots_.end()) return;
      snapshot.reserve(it->second.size());
      for (const auto& entry : it->second) {
        snapshot.push_back(entry.fn);
      }
    }
    for (const auto& fn : snapshot) {
      fn(&ev);
    }
  }

  // Waterfall 拦截器订阅：拦截器接收 (ContextT& ctx, next) 并决定是否继续传递或短路修改
  template <typename ContextT>
  Subscription intercept(std::function<void(ContextT&, const std::function<void()>&)> middleware) {
    const uint64_t id = nextId();
    const std::type_index key(typeid(ContextT));
    {
      std::scoped_lock lk(mu_);
      waterfall_slots_[key].push_back(WaterfallEntry{
          id, [mw = std::move(middleware)](void* ctx, const std::function<void()>& next) {
            mw(*static_cast<ContextT*>(ctx), next);
          }});
    }
    std::weak_ptr<bool> weak_alive = alive_;
    return Subscription([this, weak_alive, key, id]() {
      if (weak_alive.expired()) return;
      std::vector<WaterfallEntry> removed;
      {
        std::scoped_lock lk(mu_);
        auto it = waterfall_slots_.find(key);
        if (it == waterfall_slots_.end()) return;
        auto& vec = it->second;
        auto tail = std::remove_if(vec.begin(), vec.end(),
                                   [id](const WaterfallEntry& e) { return e.id == id; });
        removed.reserve(static_cast<size_t>(vec.end() - tail));
        for (auto m = tail; m != vec.end(); ++m) removed.push_back(std::move(*m));
        vec.erase(tail, vec.end());
      }
    });
  }

  // 执行 Waterfall 责任链：依次穿过全部拦截器，最后执行 terminal（若未被短路）
  template <typename ContextT>
  void runWaterfall(ContextT& ctx, std::type_identity_t<std::function<void(ContextT&)>> terminal) const {
    std::vector<std::function<void(void*, const std::function<void()>&)>> chain;
    {
      std::scoped_lock lk(mu_);
      auto it = waterfall_slots_.find(std::type_index(typeid(ContextT)));
      if (it != waterfall_slots_.end()) {
        chain.reserve(it->second.size());
        for (const auto& entry : it->second) {
          chain.push_back(entry.fn);
        }
      }
    }
    std::function<void(size_t)> dispatch = [&](size_t idx) {
      if (idx >= chain.size()) {
        if (terminal) terminal(ctx);
        return;
      }
      chain[idx](&ctx, [&]() { dispatch(idx + 1); });
    };
    dispatch(0);
  }

private:
  struct BroadcastEntry {
    uint64_t id;
    std::function<void(const void*)> fn;
  };
  struct WaterfallEntry {
    uint64_t id;
    std::function<void(void*, const std::function<void()>&)> fn;
  };

  uint64_t nextId() {
    std::scoped_lock lk(mu_);
    return ++next_id_;
  }

  mutable std::mutex mu_;
  std::shared_ptr<bool> alive_;
  uint64_t next_id_ = 0;
  std::unordered_map<std::type_index, std::vector<BroadcastEntry>> broadcast_slots_;
  std::unordered_map<std::type_index, std::vector<WaterfallEntry>> waterfall_slots_;
};

}  // namespace dsh
