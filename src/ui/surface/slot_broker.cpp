#include "ui/surface/slot_broker.h"

#include <algorithm>
#include <utility>

namespace dsh::ui {

const char* slotKindName(SlotKind kind) noexcept {
  switch (kind) {
    case SlotKind::Single: return "single";
    case SlotKind::List: return "list";
    case SlotKind::Keyed: return "keyed";
    case SlotKind::Chain: return "chain";
    case SlotKind::Hoc: return "hoc";
  }
  return "single";
}

namespace {

bool betterPriority(double pa, uint64_t sa, double pb, uint64_t sb) noexcept {
  if (pa != pb) return pa < pb;
  return sa < sb;
}

// 把 owner_data 中的渲染期输入写入槽位状态；未出现的字段保持不变。
template <class State>
void applyOwnerData(State& state, const nlohmann::json& owner_data) {
  if (!owner_data.is_object()) return;
  if (auto it = owner_data.find("props"); it != owner_data.end()) state.owner_props = *it;
  if (auto it = owner_data.find("content"); it != owner_data.end()) state.content = *it;
  if (auto it = owner_data.find("fallback"); it != owner_data.end()) state.fallback = *it;
  if (auto it = owner_data.find("entryKey"); it != owner_data.end() && it->is_string()) state.entry_key = it->get<std::string>();
}

}  // namespace

bool SlotBroker::declareSlot(std::string key, SlotKind kind, std::string owner, nlohmann::json owner_data) {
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
    applyOwnerData(state, owner_data);
    order_.push_back(key);
    slots_.emplace(std::move(key), std::move(state));
    ++revision_;
    declared = true;
  }
  if (declared) emitChange();
  return declared;
}

bool SlotBroker::setSlotOwner(std::string_view key, nlohmann::json owner_data) {
  bool changed = false;
  {
    std::scoped_lock lk(mu_);
    const auto it = slots_.find(std::string(key));
    if (it == slots_.end() || !owner_data.is_object()) return false;
    applyOwnerData(it->second, owner_data);
    ++revision_;
    changed = true;
  }
  if (changed) emitChange();
  return changed;
}

uint64_t SlotBroker::registerEntry(std::string_view slot_key, SlotEntry entry) {
  uint64_t registration = 0;
  {
    std::scoped_lock lk(mu_);
    const auto it = slots_.find(std::string(slot_key));
    if (it == slots_.end()) return 0;
    if (it->second.kind == SlotKind::List && entry.id.empty()) return 0;
    if (it->second.kind == SlotKind::Keyed && entry.key.empty()) return 0;
    // chain 候选必须携带选择器；否则永远无法当选，按 rc.4 的注册校验直接拒绝。
    if (it->second.kind == SlotKind::Chain && entry.select.is_null()) return 0;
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

bool SlotBroker::registerFactory(FactoryDef def) {
  if (def.name.empty()) return false;
  {
    std::scoped_lock lk(mu_);
    if (factories_.contains(def.name)) return false;
    if (def.plugin_id.empty()) def.plugin_id = "(anonymous)";
    if (!def.component.is_object()) return false;
    factory_order_.push_back(def.name);
    factories_.emplace(def.name, std::move(def));
    ++revision_;
  }
  emitChange();
  return true;
}

bool SlotBroker::unregisterFactory(std::string_view name) {
  bool removed = false;
  {
    std::scoped_lock lk(mu_);
    const std::string key(name);
    if (factories_.erase(key) == 0) return false;
    std::erase(factory_order_, key);
    ++revision_;
    removed = true;
  }
  if (removed) emitChange();
  return removed;
}

bool SlotBroker::declareStore(std::string name, nlohmann::json initial_state, std::vector<std::string> actions) {
  if (name.empty()) return false;
  bool existed = false;
  bool changed = false;
  {
    std::scoped_lock lk(mu_);
    auto it = stores_.find(name);
    if (it != stores_.end()) {
      existed = true;
      // 插件重启/更新后同一 store 名（pluginId:seat）的 actions 名单可能变化，必须同步替换。
      if (it->second.actions != actions) {
        it->second.actions = std::move(actions);
        ++revision_;
        changed = true;
      }
    } else {
      store_order_.push_back(name);
      stores_.emplace(std::move(name), StoreState{std::move(initial_state), std::move(actions)});
      ++revision_;
      changed = true;
    }
  }
  if (changed) emitChange();
  return !existed;
}

bool SlotBroker::setStoreState(std::string_view name, nlohmann::json state) {
  bool changed = false;
  {
    std::scoped_lock lk(mu_);
    const auto it = stores_.find(std::string(name));
    if (it == stores_.end()) return false;
    // 对账时每次都会投影一次 Store 快照；状态未变不能推高 revision，否则每次都向所有 Surface 广播整份快照。
    if (it->second.state == state) return false;
    it->second.state = std::move(state);
    ++revision_;
    changed = true;
  }
  if (changed) emitChange();
  return changed;
}

void SlotBroker::setLocale(std::string locale) {
  if (locale.empty()) locale = "zh";
  {
    std::scoped_lock lk(mu_);
    if (locale_ == locale) return;
    locale_ = std::move(locale);
    ++revision_;
  }
  emitChange();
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
    } else if (state.kind == SlotKind::Chain) {
      // chain 不做遮蔽：全部候选按 priority 升序（同优先级保持注册顺序）依次尝试。
      for (const auto& e : state.entries) winners.push_back(&e);
      std::stable_sort(winners.begin(), winners.end(), [](const StoredEntry* a, const StoredEntry* b) {
        if (a->entry.priority != b->entry.priority) return a->entry.priority < b->entry.priority;
        return a->seq < b->seq;
      });
    } else if (state.kind == SlotKind::Hoc) {
      // hoc：cell = (key 或通配, id)。同 cell 只留优先级最高者；winner 随后按 order
      // 升序（最外层在前），同 order 保持 priority/注册顺序，与 rc.4 的包裹语义一致。
      std::unordered_map<std::string, size_t> cell_index;
      for (const auto& e : state.entries) {
        std::string cell = e.entry.key;
        cell.push_back('\x1f');
        cell += e.entry.id;
        const auto [cit, inserted] = cell_index.emplace(std::move(cell), winners.size());
        if (inserted) {
          winners.push_back(&e);
          continue;
        }
        const size_t idx = cit->second;
        if (betterPriority(e.entry.priority, e.seq, winners[idx]->entry.priority, winners[idx]->seq)) {
          winners[idx] = &e;
        }
      }
      std::stable_sort(winners.begin(), winners.end(), [](const StoredEntry* a, const StoredEntry* b) {
        if (a->entry.order != b->entry.order) return a->entry.order < b->entry.order;
        if (a->entry.priority != b->entry.priority) return a->entry.priority < b->entry.priority;
        return a->seq < b->seq;
      });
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
          {"title", e->entry.title},
          {"priority", e->entry.priority},
          {"order", e->entry.order},
          {"component", e->entry.component},
          {"select", e->entry.select},
          {"locale", e->entry.locale},
          {"store", e->entry.store},
      });
    }

    slots.push_back({
        {"key", key},
        {"kind", slotKindName(state.kind)},
        {"owner", state.owner},
        {"declarationEpoch", state.declaration_epoch},
        {"shadowed", state.entries.size() - winners.size()},
        {"props", state.owner_props},
        {"content", state.content},
        {"fallback", state.fallback},
        {"entryKey", state.entry_key},
        {"entries", std::move(entries)},
    });
  }

  nlohmann::json factories = nlohmann::json::array();
  for (const auto& name : factory_order_) {
    const auto it = factories_.find(name);
    if (it == factories_.end()) continue;
    const auto& f = it->second;
    factories.push_back({
        {"name", f.name},
        {"pluginId", f.plugin_id},
        {"component", f.component},
        {"locale", f.locale},
        {"store", f.store},
    });
  }
  nlohmann::json stores = nlohmann::json::array();
  for (const auto& name : store_order_) {
    const auto it = stores_.find(name);
    if (it == stores_.end()) continue;
    stores.push_back({
        {"name", name},
        {"state", it->second.state},
        {"actions", it->second.actions},
    });
  }

  return {
      {"protocol", kProtocol},
      {"revision", revision_},
      {"epoch", epoch_},
      {"locale", locale_},
      {"slots", std::move(slots)},
      {"factories", std::move(factories)},
      {"stores", std::move(stores)},
  };
}

}  // namespace dsh::ui
