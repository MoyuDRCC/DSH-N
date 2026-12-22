#include "ui/model/subagent_catalog_store.h"

#include "agent/subagent_events.h"
#include "base/utf.h"

#include <algorithm>
#include <utility>

namespace dsh::ui {

namespace {

SubagentCatalogEntry* findIn(std::vector<SubagentCatalogEntry>& entries, std::string_view id) {
  for (auto& e : entries) if (e.id == id) return &e;
  return nullptr;
}

const SubagentCatalogEntry* findIn(const std::vector<SubagentCatalogEntry>& entries, std::string_view id) {
  for (const auto& e : entries) if (e.id == id) return &e;
  return nullptr;
}

std::wstring clipWide(std::wstring text, size_t max_len = 120) {
  if (text.size() > max_len) {
    text.resize(max_len);
    text += L"…";
  }
  return text;
}

}  // namespace

SubagentCatalogEntry SubagentCatalogStore::entryFromRecord(const SubagentSpawnRecord& rec) {
  SubagentCatalogEntry e;
  e.id = rec.child_session_id;
  e.parent_session_id = rec.parent_session_id;
  e.name = rec.name;
  e.label = rec.role_title;
  e.mode = rec.mode.empty() ? "unknown" : rec.mode;
  e.external = rec.external || e.mode == "external";
  if (e.external) e.mode = "external";
  e.agent_type = rec.agent_type;
  e.prompt_preview = rec.prompt_preview;
  e.result_summary = rec.result_summary;
  e.call_id = rec.call_id;
  e.turn = rec.turn;
  e.created_at_ms = rec.started_at_ms;
  e.duration_ms = rec.duration_ms;
  e.total_tokens = rec.total_tokens;
  e.active_since_ms = rec.active_since_ms;
  e.ended_at_ms = rec.ended_at_ms;
  e.running = rec.running;
  e.failed = rec.failed;
  e.last_turn_completed = rec.last_turn_completed;
  return e;
}

void SubagentCatalogStore::mergeRecord(SubagentCatalogEntry& e, const SubagentSpawnRecord& rec) {
  if (!rec.name.empty()) e.name = rec.name;
  if (!rec.role_title.empty()) e.label = rec.role_title;
  if (!rec.agent_type.empty()) e.agent_type = rec.agent_type;
  if (!rec.prompt_preview.empty()) e.prompt_preview = rec.prompt_preview;
  if (!rec.result_summary.empty()) e.result_summary = rec.result_summary;
  if (!rec.call_id.empty()) e.call_id = rec.call_id;
  if (rec.turn > 0) e.turn = rec.turn;
  if (rec.external || rec.mode == "external") {
    e.external = true;
    e.mode = "external";
  } else if (!e.external && !rec.mode.empty() &&
             (e.mode.empty() || e.mode == "unknown" || rec.mode != "unknown")) {
    e.mode = rec.mode;
  }
  if (rec.started_at_ms > 0) e.created_at_ms = rec.started_at_ms;
  // 来源带任何 timing 就整体采用（含合法的 0，例如回合结束后 active_since_ms 归零）；全 0 视为缺 timing，不覆盖累计值
  if (rec.duration_ms > 0 || rec.total_tokens > 0 || rec.active_since_ms > 0) {
    e.duration_ms = rec.duration_ms;
    e.total_tokens = rec.total_tokens;
    e.active_since_ms = rec.active_since_ms;
  }
  if (rec.ended_at_ms > 0) e.ended_at_ms = rec.ended_at_ms;
  // 生命周期已决定运行态时，投影即使稍旧也不得把结束的子项重新点亮或把新启动项熄灭。
  if (!e.runtime_known) {
    e.running = rec.running;
    e.failed = rec.failed;
    e.last_turn_completed = rec.last_turn_completed;
  }
}

SubagentSpawnRecord SubagentCatalogStore::recordFromEntry(const SubagentCatalogEntry& e, int depth) {
  SubagentSpawnRecord rec;
  rec.child_session_id = e.id;
  rec.parent_session_id = e.parent_session_id;
  rec.name = e.name;
  rec.role_title = e.label;
  rec.agent_type = e.agent_type;
  rec.prompt_preview = e.prompt_preview;
  rec.result_summary = e.result_summary;
  rec.call_id = e.call_id;
  rec.turn = e.turn;
  rec.mode = e.mode.empty() ? "unknown" : e.mode;
  rec.depth = depth;
  rec.external = e.external;
  rec.running = e.running && !e.external;
  rec.failed = e.failed;
  rec.last_turn_completed = e.last_turn_completed;
  rec.started_at_ms = e.created_at_ms;
  rec.duration_ms = e.duration_ms;
  rec.total_tokens = e.total_tokens;
  rec.active_since_ms = e.active_since_ms;
  rec.ended_at_ms = e.ended_at_ms;
  return rec;
}

int SubagentCatalogStore::derivedRunningCount(const ParentCatalog& catalog) noexcept {
  int running = 0;
  for (const auto& e : catalog.entries) {
    if (e.running && !e.external) ++running;
  }
  return running;
}

void SubagentCatalogStore::advanceGeneration(ParentCatalog& catalog) {
  ++catalog.generation;
  for (auto& e : catalog.entries) {
    e.generation = catalog.generation;
    e.loaded = catalog.loaded;
  }
}

SubagentCatalogStore::ParentCatalog& SubagentCatalogStore::ensureCatalog(std::string_view parent_session_id) {
  auto [it, inserted] = catalogs_.try_emplace(std::string(parent_session_id));
  (void)inserted;
  return it->second;
}

bool SubagentCatalogStore::noteLifecycle(const agent::SubagentLifecycleNotice& notice) {
  const std::string parent(notice.parent_session_id);
  if (parent.empty()) return false;
  auto& cat = ensureCatalog(parent);
  if (notice.seq != 0) {
    if (notice.seq < cat.lifecycle_seq) return false;
    cat.lifecycle_seq = notice.seq;
  }

  if (!notice.id.empty()) {
    SubagentCatalogEntry* entry = findIn(cat.entries, notice.id);
    if (entry == nullptr) {
      SubagentCatalogEntry created;
      created.id = notice.id;
      created.parent_session_id = parent;
      created.mode = notice.local ? "unknown" : "external";
      created.external = !notice.local;
      cat.entries.push_back(std::move(created));
      entry = &cat.entries.back();
    }
    if (!notice.provider.empty()) entry->provider = notice.provider;
    if (!notice.local) {
      entry->external = true;
      entry->mode = "external";
    }
    entry->runtime_known = true;
    if (notice.start) {
      entry->running = true;
      entry->failed = false;
      entry->last_turn_completed = false;
      entry->ended_at_ms = 0;
      entry->result_summary.clear();
    } else {
      entry->running = false;
      entry->failed = notice.stop_reason == "error";
      entry->last_turn_completed = notice.stop_reason == "completed";
      if (!notice.last_assistant_message.empty()) {
        entry->result_summary = clipWide(utf::utf8ToWide(notice.last_assistant_message));
      }
    }
  }

  // 注册表给的数是该父会话全部直接运行槽位；父行/侧栏口径要剔除已知 external 子项。
  cat.has_running_authority = true;
  cat.authoritative_running_children = std::max(0, notice.running_children);
  advanceGeneration(cat);
  return true;
}

bool SubagentCatalogStore::replaceProjection(std::string_view parent_session_id,
                                               const std::vector<SubagentSpawnRecord>& rows) {
  const std::string parent(parent_session_id);
  if (parent.empty()) return false;
  auto& cat = ensureCatalog(parent);
  const std::vector<SubagentCatalogEntry> old = cat.entries;
  std::vector<SubagentCatalogEntry> next;
  next.reserve(rows.size() + old.size());
  std::vector<std::string> seen;
  seen.reserve(rows.size());
  for (const auto& rec : rows) {
    if (rec.child_session_id.empty()) continue;
    if (std::find(seen.begin(), seen.end(), rec.child_session_id) != seen.end()) continue;
    seen.push_back(rec.child_session_id);
    SubagentCatalogEntry entry;
    if (const auto* previous = findIn(old, rec.child_session_id)) {
      entry = *previous;
      mergeRecord(entry, rec);
    } else {
      entry = entryFromRecord(rec);
    }
    entry.parent_session_id = parent;
    next.push_back(std::move(entry));
  }
  // 生命周期已确认仍在运行、但快照尚未看见的并发子项不能丢；其余缺席项按快照删除。
  for (const auto& previous : old) {
    if (std::find(seen.begin(), seen.end(), previous.id) != seen.end()) continue;
    if (previous.runtime_known && previous.running) next.push_back(previous);
  }
  cat.entries = std::move(next);
  cat.loaded = true;
  cat.state = SubagentCatalogLoadState::Ready;
  cat.error.clear();
  advanceGeneration(cat);
  return true;
}

bool SubagentCatalogStore::mergeProjection(std::string_view parent_session_id,
                                             const std::vector<SubagentSpawnRecord>& rows) {
  const std::string parent(parent_session_id);
  if (parent.empty()) return false;
  auto& cat = ensureCatalog(parent);
  for (const auto& rec : rows) {
    if (rec.child_session_id.empty()) continue;
    if (SubagentCatalogEntry* entry = findIn(cat.entries, rec.child_session_id)) {
      mergeRecord(*entry, rec);
    } else {
      auto created = entryFromRecord(rec);
      created.parent_session_id = parent;
      cat.entries.push_back(std::move(created));
    }
  }
  cat.loaded = true;
  cat.state = SubagentCatalogLoadState::Ready;
  cat.error.clear();
  advanceGeneration(cat);
  return true;
}

bool SubagentCatalogStore::applyDescendantSnapshot(std::string_view root_session_id,
                                                    const std::vector<SubagentSpawnRecord>& rows) {
  const std::string root(root_session_id);
  if (root.empty()) return false;
  std::unordered_map<std::string, std::vector<SubagentSpawnRecord>> grouped;
  std::vector<std::string> order;
  for (const auto& rec : rows) {
    if (rec.child_session_id.empty()) continue;
    std::string parent = rec.parent_session_id;
    if (parent.empty() && rec.depth == 0) parent = root;
    if (parent.empty()) continue;
    auto [it, inserted] = grouped.try_emplace(parent);
    if (inserted) order.push_back(parent);
    it->second.push_back(rec);
  }
  bool changed = false;
  // 完整后代快照：每个父分组按快照替换（与 replaceProjection 同一口径，保留并发运行项），
  // 已删除/被过滤的子项不会像 merge 那样永久残留。
  for (const auto& parent : order) changed = replaceProjection(parent, grouped.at(parent)) || changed;
  // 上次快照里有、这次没有的父分组：其子项已消失，按空快照裁剪。
  auto& previous = descendant_parents_[root];
  for (const auto& parent : previous) {
    if (std::find(order.begin(), order.end(), parent) == order.end()) changed = replaceProjection(parent, {}) || changed;
  }
  previous = order;
  return changed;
}

void SubagentCatalogStore::markLoading(std::string_view parent_session_id) {
  if (parent_session_id.empty()) return;
  auto& cat = ensureCatalog(parent_session_id);
  cat.state = SubagentCatalogLoadState::Loading;
  cat.error.clear();
  advanceGeneration(cat);
}

void SubagentCatalogStore::setError(std::string_view parent_session_id, std::string error) {
  if (parent_session_id.empty()) return;
  auto& cat = ensureCatalog(parent_session_id);
  cat.state = SubagentCatalogLoadState::Error;
  cat.loaded = false;
  cat.error = std::move(error);
  advanceGeneration(cat);
}

void SubagentCatalogStore::setMigrationRequired(std::string_view parent_session_id, std::string diagnostic) {
  if (parent_session_id.empty()) return;
  auto& cat = ensureCatalog(parent_session_id);
  cat.state = SubagentCatalogLoadState::MigrationRequired;
  cat.loaded = false;
  cat.error = std::move(diagnostic);
  advanceGeneration(cat);
}

void SubagentCatalogStore::noteDiagnostic(std::string_view parent_session_id,
                                          std::string_view child_session_id,
                                          std::string diagnostic) {
  const std::string parent(parent_session_id);
  if (parent.empty() || child_session_id.empty()) return;
  auto& cat = ensureCatalog(parent);
  SubagentCatalogEntry* entry = findIn(cat.entries, child_session_id);
  if (entry == nullptr) {
    SubagentCatalogEntry created;
    created.id = child_session_id;
    created.parent_session_id = parent;
    cat.entries.push_back(std::move(created));
    entry = &cat.entries.back();
  }
  entry->diagnostic = std::move(diagnostic);
  advanceGeneration(cat);
}

void SubagentCatalogStore::clear() {
  catalogs_.clear();
  descendant_parents_.clear();
}

SubagentCatalogLoadState SubagentCatalogStore::state(std::string_view parent_session_id) const noexcept {
  auto it = catalogs_.find(std::string(parent_session_id));
  return it == catalogs_.end() ? SubagentCatalogLoadState::Idle : it->second.state;
}

bool SubagentCatalogStore::loaded(std::string_view parent_session_id) const noexcept {
  auto it = catalogs_.find(std::string(parent_session_id));
  return it != catalogs_.end() && it->second.loaded;
}

const std::string& SubagentCatalogStore::error(std::string_view parent_session_id) const noexcept {
  static const std::string kEmpty;
  auto it = catalogs_.find(std::string(parent_session_id));
  return it == catalogs_.end() ? kEmpty : it->second.error;
}

uint64_t SubagentCatalogStore::generation(std::string_view parent_session_id) const noexcept {
  auto it = catalogs_.find(std::string(parent_session_id));
  return it == catalogs_.end() ? 0 : it->second.generation;
}

const std::vector<SubagentCatalogEntry>* SubagentCatalogStore::entries(std::string_view parent_session_id) const noexcept {
  auto it = catalogs_.find(std::string(parent_session_id));
  return it == catalogs_.end() ? nullptr : &it->second.entries;
}

const SubagentCatalogEntry* SubagentCatalogStore::findEntry(std::string_view parent_session_id,
                                                           std::string_view child_session_id) const noexcept {
  auto it = catalogs_.find(std::string(parent_session_id));
  return it == catalogs_.end() ? nullptr : findIn(it->second.entries, child_session_id);
}

const SubagentCatalogEntry* SubagentCatalogStore::findEntryByChild(std::string_view child_session_id) const noexcept {
  if (child_session_id.empty()) return nullptr;
  for (const auto& [_, catalog] : catalogs_) {
    if (const auto* entry = findIn(catalog.entries, child_session_id)) return entry;
  }
  return nullptr;
}

int SubagentCatalogStore::runningCount(std::string_view parent_session_id) const noexcept {
  auto it = catalogs_.find(std::string(parent_session_id));
  if (it == catalogs_.end()) return 0;
  const auto& catalog = it->second;
  if (!catalog.has_running_authority) return derivedRunningCount(catalog);
  int external_running = 0;
  for (const auto& e : catalog.entries) {
    // authority 来自运行时的 running_children（包含 external）；投影已知的 external 也必须扣除。
    if (e.running && e.external) ++external_running;
  }
  return std::max(0, catalog.authoritative_running_children - external_running);
}

std::vector<SubagentSpawnRecord> SubagentCatalogStore::recordsFor(std::string_view parent_session_id) const {
  std::vector<SubagentSpawnRecord> out;
  auto it = catalogs_.find(std::string(parent_session_id));
  if (it == catalogs_.end()) return out;
  out.reserve(it->second.entries.size());
  for (const auto& e : it->second.entries) out.push_back(recordFromEntry(e, 0));
  return out;
}

void SubagentCatalogStore::collectDescendants(std::string_view parent_session_id, int depth,
                                               std::vector<std::string>& seen,
                                               std::vector<SubagentSpawnRecord>& out) const {
  auto it = catalogs_.find(std::string(parent_session_id));
  if (it == catalogs_.end()) return;
  for (const auto& e : it->second.entries) {
    if (e.id.empty()) continue;
    if (std::find(seen.begin(), seen.end(), e.id) != seen.end()) continue;
    seen.push_back(e.id);
    out.push_back(recordFromEntry(e, depth));
    if (!e.external && e.mode != "external") collectDescendants(e.id, depth + 1, seen, out);
  }
}

std::vector<SubagentSpawnRecord> SubagentCatalogStore::descendants(std::string_view root_session_id) const {
  std::vector<SubagentSpawnRecord> out;
  std::vector<std::string> seen;
  collectDescendants(root_session_id, 0, seen, out);
  return out;
}

}  // namespace dsh::ui
