#include "ui/surface/slot_broker.h"

#include <algorithm>
#include <utility>

namespace dsh::ui {

const char* slotKindName(SlotKind kind) noexcept {
  switch (kind) {
    case SlotKind::Single: return "single";
    case SlotKind::List: return "list";
    case SlotKind::Keyed: return "keyed";
  }
  return "single";
}

namespace {

bool betterPriority(double pa, uint64_t sa, double pb, uint64_t sb) noexcept {
  if (pa != pb) return pa < pb;
  return sa < sb;
}

}  // namespace

bool SlotBroker::declareSlot(std::string key, SlotKind kind, std::string owner) {
  if (key.empty() || owner.empty()) return false;
  bool declared = false;
  {
    std::scoped_lock lk(mu_);
    const auto it = slots_.find(key);
    if (it != slots_.end()) {
      // 同一所有者重复声明幂等；不同所有者或不同基数视为声明所有权冲突。
      return it->second.owner == owner && it->second.kind == kind;
    }
    SlotState state;
    state.kind = kind;
    state.owner = std::move(owner);
    state.declaration_epoch = next_decl_epoch_++;
    order_.push_back(key);
    slots_.emplace(std::move(key), std::move(state));
    ++revision_;
    declared = true;
  }
  if (declared) emitChange();
  return declared;
}

uint64_t SlotBroker::registerEntry(std::string_view slot_key, SlotEntry entry) {
  uint64_t registration = 0;
  {
    std::scoped_lock lk(mu_);
    const auto it = slots_.find(std::string(slot_key));
    if (it == slots_.end()) return 0;
    if (it->second.kind == SlotKind::List && entry.id.empty()) return 0;
    if (it->second.kind == SlotKind::Keyed && entry.key.empty()) return 0;
    if (entry.plugin_id.empty()) entry.plugin_id = "(anonymous)";
    registration = next_registration_++;
    it->second.entries.push_back(StoredEntry{registration, next_seq_++, std::move(entry)});
    ++revision_;
  }
  emitChange();
  return registration;
}

bool SlotBroker::unregisterEntry(uint64_t registration) {
  bool removed = false;
  {
    std::scoped_lock lk(mu_);
    for (auto& [key, state] : slots_) {
      const auto it = std::find_if(state.entries.begin(), state.entries.end(),
                                   [registration](const StoredEntry& e) { return e.registration == registration; });
      if (it == state.entries.end()) continue;
      state.entries.erase(it);
      ++revision_;
      removed = true;
      break;
    }
  }
  if (removed) emitChange();
  return removed;
}

size_t SlotBroker::unregisterPlugin(std::string_view plugin_id) {
  size_t removed = 0;
  {
    std::scoped_lock lk(mu_);
    for (auto& [key, state] : slots_) {
      const auto before = state.entries.size();
      std::erase_if(state.entries, [plugin_id](const StoredEntry& e) { return e.entry.plugin_id == plugin_id; });
      removed += before - state.entries.size();
    }
    if (removed > 0) ++revision_;
  }
  if (removed > 0) emitChange();
  return removed;
}

void SlotBroker::bumpEpoch() {
  {
    std::scoped_lock lk(mu_);
    ++epoch_;
    ++revision_;
  }
  emitChange();
}

uint64_t SlotBroker::revision() const noexcept {
  std::scoped_lock lk(mu_);
  return revision_;
}

uint64_t SlotBroker::epoch() const noexcept {
  std::scoped_lock lk(mu_);
  return epoch_;
}

uint64_t SlotBroker::addChangeListener(ChangeListener listener) {
  if (!listener) return 0;
  std::scoped_lock lk(mu_);
  const uint64_t id = next_listener_++;
  listeners_.emplace(id, std::move(listener));
  return id;
}

void SlotBroker::removeChangeListener(uint64_t listener_id) {
  if (listener_id == 0) return;
  std::scoped_lock lk(mu_);
  listeners_.erase(listener_id);
}

void SlotBroker::emitChange() {
  // 投递通道串行化：并发 emit 在 emit_mu_ 上排队；同线程重入只登记变更，由最外层循环补发最新快照。
  std::lock_guard<std::recursive_mutex> emit_lock(emit_mu_);
  if (emit_active_) return;
  emit_active_ = true;
  try {
    // 循环直到已投递的 revision 追上最新 revision：回调期间发生的修改会在本轮补发，
    // 不会出现旧快照在较新快照之后到达监听者。
    for (;;) {
      nlohmann::json snap;
      std::vector<ChangeListener> callbacks;
      uint64_t snapshot_revision = 0;
      {
        std::scoped_lock lk(mu_);
        if (revision_ <= last_notified_revision_) break;
        snap = buildSnapshotLocked();
        snapshot_revision = revision_;
        callbacks.reserve(listeners_.size());
        for (const auto& [id, fn] : listeners_) callbacks.push_back(fn);
      }
      if (callbacks.empty()) {
        last_notified_revision_ = snapshot_revision;
        break;
      }
      // 回调在状态锁外执行，避免监听者读取 broker/snapshot 时重入死锁。
      for (const auto& fn : callbacks) {
        if (fn) fn(snap);
      }
      if (snapshot_revision > last_notified_revision_) last_notified_revision_ = snapshot_revision;
    }
  } catch (...) {
    emit_active_ = false;
    throw;
  }
  emit_active_ = false;
}

nlohmann::json SlotBroker::snapshot() const {
  std::scoped_lock lk(mu_);
  return buildSnapshotLocked();
}

nlohmann::json SlotBroker::buildSnapshotLocked() const {
  nlohmann::json slots = nlohmann::json::array();
  for (const auto& key : order_) {
    const auto it = slots_.find(key);
    if (it == slots_.end()) continue;
    const SlotState& state = it->second;

    std::vector<const StoredEntry*> winners;
    if (state.kind == SlotKind::Single) {
      const StoredEntry* best = nullptr;
      for (const auto& e : state.entries) {
        if (!best || betterPriority(e.entry.priority, e.seq, best->entry.priority, best->seq)) best = &e;
      }
      if (best) winners.push_back(best);
    } else {
      // 按单元格（list=id，keyed=key）聚合并选出优先级最高的候选。
      std::unordered_map<std::string, size_t> cell_index;
      for (const auto& e : state.entries) {
        const std::string& cell = state.kind == SlotKind::List ? e.entry.id : e.entry.key;
        const auto [cit, inserted] = cell_index.emplace(cell, winners.size());
        if (inserted) {
          winners.push_back(&e);
          continue;
        }
        const size_t idx = cit->second;
        if (betterPriority(e.entry.priority, e.seq, winners[idx]->entry.priority, winners[idx]->seq)) {
          winners[idx] = &e;
        }
      }
      if (state.kind == SlotKind::List) {
        std::stable_sort(winners.begin(), winners.end(), [](const StoredEntry* a, const StoredEntry* b) {
          if (a->entry.order != b->entry.order) return a->entry.order < b->entry.order;
          return a->seq < b->seq;
        });
      } else {
        std::stable_sort(winners.begin(), winners.end(), [](const StoredEntry* a, const StoredEntry* b) {
          if (a->entry.key != b->entry.key) return a->entry.key < b->entry.key;
          return a->seq < b->seq;
        });
      }
    }

    nlohmann::json entries = nlohmann::json::array();
    for (const StoredEntry* e : winners) {
      entries.push_back({
          {"registration", e->registration},
          {"id", e->entry.id},
          {"key", e->entry.key},
          {"pluginId", e->entry.plugin_id},
          {"priority", e->entry.priority},
          {"order", e->entry.order},
          {"component", e->entry.component},
      });
    }

    slots.push_back({
        {"key", key},
        {"kind", slotKindName(state.kind)},
        {"owner", state.owner},
        {"declarationEpoch", state.declaration_epoch},
        {"shadowed", state.entries.size() - winners.size()},
        {"entries", std::move(entries)},
    });
  }

  return {
      {"protocol", kProtocol},
      {"revision", revision_},
      {"epoch", epoch_},
      {"slots", std::move(slots)},
  };
}

}  // namespace dsh::ui
