#include "plugin/host_api_dispatcher.h"

#include "compat/locks.h"
#include "compat/paths.h"
#include "plugin/services/host_query_service.h"
#include "plugin/services/ui_contribution_store.h"
#include "proto/rpc/jsonrpc_peer.h"

#include <algorithm>
#include <cstdint>
#include <fstream>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <sstream>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "plugin/host_api_dispatcher_internal.h"

namespace dsh::plugin {

using namespace host_api_dispatcher_detail;

bool HostApiDispatcher::isSlotDeclared(std::string_view raw_name) noexcept {
  return findNativeSlot(raw_name) != nullptr;
}

nlohmann::json HostApiDispatcher::listDeclaredSlots() {
  nlohmann::json out = nlohmann::json::array();
  for (const auto& def : kNativeSlots) {
    out.push_back({{"name", def.name},
                   {"rc4Alias", def.rc4_alias},
                   {"keyed", def.keyed},
                   {"kind", def.keyed ? "keyed" : (def.card == 1 ? "single" : (def.card == 2 ? "hoc" : (def.card == 3 ? "chain" : "list")))},
                   {"scope", def.session_scope ? "session" : "root"}});
  }
  return {{"slots", std::move(out)}};
}

nlohmann::json HostApiDispatcher::listSurfaceReactSlots() {
  nlohmann::json out = nlohmann::json::array();
  for (const auto& def : kNativeSlots) {
    if (def.group != SlotGroup::SurfaceReact) continue;
    out.push_back({{"name", def.name},
                   {"keyed", def.keyed},
                   {"kind", def.keyed ? "keyed" : (def.card == 1 ? "single" : (def.card == 2 ? "hoc" : (def.card == 3 ? "chain" : "list")))},
                   {"scope", def.session_scope ? "session" : "root"}});
  }
  return out;
}

nlohmann::json HostApiDispatcher::registerSlot(const Context& ctx, const nlohmann::json& options) {
  requireAnyCap(ctx.capabilities, {"ui_contributions"}, "ui_contributions");
  if (!options.is_object()) throw JsonRpcErrorException::invalidParams("slot registration options must be an object");
  const std::string raw_name = strParam(options, "name");
  const NativeSlotDef* def = findNativeSlot(raw_name);
  if (!def) throw JsonRpcErrorException::invalidParams("slot \"" + raw_name + "\" is not declared");

  int priority = 0;
  int order = 0;
  if (!strictIntParam(options, "priority", priority)) {
    throw JsonRpcErrorException::invalidParams("priority must be an integer in 32-bit range");
  }
  if (!strictIntParam(options, "order", order)) {
    throw JsonRpcErrorException::invalidParams("order must be an integer in 32-bit range");
  }
  std::string cell_id;
  std::string cell_key;
  if (def->keyed) {
    cell_key = strParam(options, "key");
    if (cell_key.empty()) {
      throw JsonRpcErrorException::invalidParams("keyed slot \"" + std::string(def->name) + "\" requires options.key");
    }
    cell_id = strParam(options, "id");
  } else if (def->card != 0) {
    // rc.4 single / chain：id 可选；hoc 的 id（层键）必填（slot-catalog:552）
    cell_id = strParam(options, "id");
    if (def->card == 2) {
      if (cell_id.empty()) {
        throw JsonRpcErrorException::invalidParams("hoc slot \"" + std::string(def->name) + "\" requires options.id");
      }
      // hoc 的 key（派发键）可选：缺省为通配层，与 id 一起决定同层遮蔽
      cell_key = strParam(options, "key");
    }
    if (def->card == 3) {
      const auto sel = options.find("select");
      if (sel == options.end() || sel->is_null()) {
        throw JsonRpcErrorException::invalidParams("chain slot \"" + std::string(def->name) + "\" requires options.select");
      }
    }
  } else {
    cell_id = strParam(options, "id");
    if (cell_id.empty()) {
      throw JsonRpcErrorException::invalidParams("list slot \"" + std::string(def->name) + "\" requires options.id");
    }
  }
  // 新座位的归属键优先读专用字段；缺省时回退到条目 id（store 解析同样回退，避免条目被静默丢弃）
  if (def->group == SlotGroup::SessionBadges) {
    std::string sid = strParam(options, "sessionId");
    if (sid.empty()) sid = strParam(options, "session_id");
    if (sid.empty()) sid = cell_id;
    if (sid.empty()) {
      throw JsonRpcErrorException::invalidParams("sidebar.session.badges requires id or options.sessionId");
    }
  } else if (def->group == SlotGroup::WorkspaceMarks) {
    std::string target = strParam(options, "workspaceId");
    if (target.empty()) target = strParam(options, "pathKey");
    if (target.empty()) target = strParam(options, "key");
    if (target.empty()) target = cell_id;
    if (target.empty()) {
      throw JsonRpcErrorException::invalidParams("workspace.mark requires id or options.workspaceId/pathKey");
    }
  }

  nlohmann::json item = nlohmann::json::object();
  for (auto it = options.begin(); it != options.end(); ++it) {
    const std::string& k = it.key();
    if (k == "name" || k == "id" || k == "key" || k == "order" || k == "priority" || k == "store") continue;
    item[k] = it.value();
  }
  if (def->group == SlotGroup::SurfaceReact && def->card == 3) {
    // rc.4 的 chain select 是 JS 函数；经 QuickJS 桥接后只能得到字符串（如 "<function>"），无法执行。
    // DSH-N 的 SlotSurface 只求值声明式选择器（true 或对象）：函数型/非法 select 直接拒绝，不再静默恒命中。
    const auto sit = item.find("select");
    if (sit != item.end() && !sit->is_boolean() && !sit->is_object()) {
      throw JsonRpcErrorException::invalidParams(
          "chain slot \"" + std::string(def->name) +
          "\" requires a declarative select (true or a selector object {prop,equals,in,truthy,all,any,not}); function selectors are not supported");
    }
  }
  if (def->group == SlotGroup::SurfaceReact) {
    // 动态 React 组件模块必须位于该插件 web 根下；文件存在性与 import 失败由 Surface 侧诊断
    const auto cit = item.find("component");
    if (cit == item.end() || !cit->is_string() || cit->get_ref<const std::string&>().empty()) {
      throw JsonRpcErrorException::invalidParams(
          "surface slot \"" + std::string(def->name) + "\" requires component module path (register(options, 'panel.js'))");
    }
  }
  // rc.4 list 槽位的 label 选项是显示文本；DSH-N 原生条目双语，未显式给 labelZh/labelEn 时两边都用它
  if (item.contains("label") && item["label"].is_string()) {
    if (!item.contains("labelZh")) item["labelZh"] = item["label"];
    if (!item.contains("labelEn")) item["labelEn"] = item["label"];
  }

  bool has_seat = false;
  uint64_t seat = 0;
  nlohmann::json seat_state = nlohmann::json::object();
  std::vector<std::string> seat_actions;
  auto sit = options.find("store");
  if (sit != options.end() && !sit->is_null()) {
    if (!sit->is_object()) {
      throw JsonRpcErrorException::invalidParams("store must be a seat returned by dsh.slots.defineStore");
    }
    seat = uintParam(*sit, "seatId", 0);
    if (seat == 0) throw JsonRpcErrorException::invalidParams("store seat requires a positive seatId");
    has_seat = true;
    auto st = sit->find("state");
    if (st != sit->end() && !st->is_null()) {
      if (!st->is_object()) throw JsonRpcErrorException::invalidParams("store seat state must be an object");
      seat_state = *st;
    }
    if (const auto ait = sit->find("actions"); ait != sit->end() && ait->is_array()) {
      for (const auto& action : *ait) {
        if (action.is_string()) seat_actions.push_back(action.get<std::string>());
      }
    }
  }

  ensureSlotCleanupHooks(ctx);
  std::vector<PendingSlotApply> pending;
  uint64_t registration_id = 0;
  {
    auto& reg = slotRegistry();
    std::scoped_lock lk(reg.mu);
    auto& table = reg.plugins[ctx.plugin_id];
    table.services = ctx.services;
    table.bus = ctx.bus;
    // 冲突判定是全局的（rc.4 只有一个 SlotCore 注册表）：任一已注册插件的同槽位同 cell 同 priority 都算占用
    for (const auto& kv : reg.plugins) {
      for (const auto& existing : kv.second.entries) {
        if (existing.def != def || existing.priority != priority) continue;
        // rc.4 冲突口径：keyed 按 key；list 按 id；hoc 按 (id,key) 层；single/chain 无 cell 身份（可同优先级多候选）
        const bool conflict = def->keyed ? (existing.cell_key == cell_key)
                              : def->card == 2 ? (existing.cell_id == cell_id && existing.cell_key == cell_key)
                              : (def->card == 1 || def->card == 3) ? false
                              : (existing.cell_id == cell_id);
        if (conflict) {
          const std::string cell = def->keyed ? ("entry for key \"" + cell_key + "\"")
                                  : def->card == 2 ? ("hoc layer for id \"" + cell_id + "\" key \"" + cell_key + "\"")
                                              : ("entry with id \"" + cell_id + "\"");
          throw JsonRpcErrorException::invalidParams(
              "slot \"" + std::string(def->name) + "\" already has an " + cell + " at priority " +
              std::to_string(priority) + " — register at a different priority to shadow it (lowest renders)");
        }
      }
    }
    if (has_seat) {
      auto pin = table.seats.find(seat);
      if (pin == table.seats.end()) {
        table.seats.emplace(seat, SeatPin{def->session_scope, 1, std::move(seat_state), std::move(seat_actions)});
      } else if (pin->second.session_scope != def->session_scope) {
        throw JsonRpcErrorException::invalidParams(
            "store handle mounted under \"" + std::string(def->name) + "\" (scope \"" +
            (def->session_scope ? "session" : "root") + "\") is already mounted under scope \"" +
            (pin->second.session_scope ? "session" : "root") + "\" — one handle, one scope");
      } else {
        pin->second.refs += 1;
      }
    }
    SlotEntry entry;
    entry.id = reg.next_entry_id++;
    entry.plugin_id = ctx.plugin_id;
    entry.def = def;
    entry.cell_id = std::move(cell_id);
    entry.cell_key = std::move(cell_key);
    entry.order = order;
    entry.priority = priority;
    entry.seq = reg.next_seq++;
    entry.item = std::move(item);
    entry.has_seat = has_seat;
    entry.seat = seat;
    registration_id = entry.id;
    table.entries.push_back(std::move(entry));
    pending = recomputeSlotGroupLocked(reg, def->group);
    applyPendingSlotStores(pending);
  }
  publishPendingSlotChanges(pending);
  return {{"ok", true}, {"id", registration_id}};
}

nlohmann::json HostApiDispatcher::surfaceSlotEntries() {
  struct Candidate {
    const SlotEntry* entry;
    const PluginSlotTable* table;
  };
  std::vector<Candidate> all;
  auto& reg = slotRegistry();
  std::scoped_lock lk(reg.mu);
  for (const auto& [plugin_id, table] : reg.plugins) {
    (void)plugin_id;
    for (const auto& entry : table.entries) {
      if (entry.def && entry.def->group == SlotGroup::SurfaceReact) all.push_back({&entry, &table});
    }
  }
  // 全局候选表交给原生 SlotBroker 完成 priority/order 排序与同 cell 遮蔽
  std::stable_sort(all.begin(), all.end(), [](const Candidate& a, const Candidate& b) {
    if (a.entry->priority != b.entry->priority) return a.entry->priority < b.entry->priority;
    if (a.entry->order != b.entry->order) return a.entry->order < b.entry->order;
    return a.entry->seq < b.entry->seq;
  });
  nlohmann::json out = nlohmann::json::array();
  for (const auto& cand : all) {
    const SlotEntry& e = *cand.entry;
    nlohmann::json item = {
        {"slot", e.def->name},
        {"id", e.cell_id},
        {"key", e.cell_key},
        {"pluginId", e.plugin_id},
        {"order", e.order},
        {"priority", e.priority},
        {"seq", e.seq},
        // 原始声明（不夹带 Store state 覆盖），Surface 读取 component/locale/export/props 等元数据。
        {"item", e.item},
        // Store seat 的当前 state 覆盖在静态条目之上（与原生槽位投影同一份 effectiveEntryItem）
        {"fields", effectiveEntryItem(e, *cand.table)},
    };
    if (e.has_seat) {
      if (const auto pit = cand.table->seats.find(e.seat); pit != cand.table->seats.end()) {
        // 名称由 plugin_id + seat id 组成，全局唯一；Surface 侧据此 declareStore / dispatchStoreAction
        item["store"] = {{"name", e.plugin_id + ":" + std::to_string(e.seat)},
                         {"seat", e.seat},
                         {"state", pit->second.state},
                         {"actions", pit->second.actions}};
      }
    }
    out.push_back(std::move(item));
  }
  return out;
}

nlohmann::json HostApiDispatcher::unregisterSlot(const Context& ctx, uint64_t registration_id) {
  requireAnyCap(ctx.capabilities, {"ui_contributions"}, "ui_contributions");
  std::vector<PendingSlotApply> pending;
  bool removed = false;
  {
    auto& reg = slotRegistry();
    std::scoped_lock lk(reg.mu);
    auto pit = reg.plugins.find(ctx.plugin_id);
    if (pit == reg.plugins.end()) return {{"ok", true}, {"removed", false}};
    auto& table = pit->second;
    auto eit = std::find_if(table.entries.begin(), table.entries.end(),
                            [registration_id](const SlotEntry& e) { return e.id == registration_id; });
    if (eit == table.entries.end()) return {{"ok", true}, {"removed", false}};
    const NativeSlotDef* def = eit->def;
    if (eit->has_seat) {
      auto pin = table.seats.find(eit->seat);
      if (pin != table.seats.end() && --pin->second.refs <= 0) table.seats.erase(pin);
    }
    table.entries.erase(eit);
    pending = recomputeSlotGroupLocked(reg, def->group);
    applyPendingSlotStores(pending);
    removed = true;
  }
  publishPendingSlotChanges(pending);
  return {{"ok", true}, {"removed", removed}};
}

nlohmann::json HostApiDispatcher::syncSlotStore(const Context& ctx, uint64_t seat_id, const nlohmann::json& state) {
  requireAnyCap(ctx.capabilities, {"ui_contributions"}, "ui_contributions");
  if (seat_id == 0) throw JsonRpcErrorException::invalidParams("seat is required");
  if (!state.is_object()) throw JsonRpcErrorException::invalidParams("store state must be an object");

  std::vector<PendingSlotApply> pending;
  int bound_entries = 0;
  {
    auto& reg = slotRegistry();
    std::scoped_lock lk(reg.mu);
    auto pit = reg.plugins.find(ctx.plugin_id);
    if (pit == reg.plugins.end()) throw JsonRpcErrorException::invalidParams("unknown store seat: " + std::to_string(seat_id));
    auto& table = pit->second;
    auto pin = table.seats.find(seat_id);
    if (pin == table.seats.end()) throw JsonRpcErrorException::invalidParams("unknown store seat: " + std::to_string(seat_id));
    pin->second.state = state;
    std::vector<SlotGroup> groups;
    for (const auto& entry : table.entries) {
      if (!entry.has_seat || entry.seat != seat_id || !entry.def) continue;
      ++bound_entries;
      if (std::find(groups.begin(), groups.end(), entry.def->group) == groups.end()) groups.push_back(entry.def->group);
    }
    for (SlotGroup group : groups) {
      auto part = recomputeSlotGroupLocked(reg, group);
      pending.insert(pending.end(), std::make_move_iterator(part.begin()), std::make_move_iterator(part.end()));
    }
    applyPendingSlotStores(pending);
  }
  publishPendingSlotChanges(pending);
  return {{"ok", true}, {"updated", bound_entries}};
}

nlohmann::json HostApiDispatcher::listSlots(const Context& ctx) {
  requireAnyCap(ctx.capabilities, {"ui_contributions"}, "ui_contributions");
  nlohmann::json out = nlohmann::json::array();
  auto& reg = slotRegistry();
  std::scoped_lock lk(reg.mu);
  auto pit = reg.plugins.find(ctx.plugin_id);
  if (pit == reg.plugins.end()) return {{"entries", std::move(out)}};
  for (const auto& entry : pit->second.entries) {
    if (!entry.def) continue;
    out.push_back({{"registrationId", entry.id},
                   {"slot", entry.def->name},
                   {"entryId", entry.cell_id},
                   {"entryKey", entry.cell_key},
                   {"order", entry.order},
                   {"priority", entry.priority},
                   {"seat", entry.has_seat ? entry.seat : 0}});
  }
  return {{"entries", std::move(out)}};
}

void HostApiDispatcher::clearSlotsForPlugin(std::string_view plugin_id) {
  auto& reg = slotRegistry();
  std::vector<PendingSlotApply> pending;
  {
    std::scoped_lock lk(reg.mu);
    // 插件停用/卸载后其清理钩子不再需要；重新激活时会重新挂接，保持钩子表有界
    reg.hooks.erase(std::remove_if(reg.hooks.begin(), reg.hooks.end(),
                                   [&](const std::unique_ptr<SlotCleanupHook>& h) {
                                     return !h || h->bus.expired() || h->plugin_id == plugin_id;
                                   }),
                    reg.hooks.end());
    auto pit = reg.plugins.find(std::string(plugin_id));
    if (pit == reg.plugins.end()) return;
    std::vector<SlotGroup> groups;
    for (const auto& entry : pit->second.entries) {
      if (!entry.def) continue;
      if (std::find(groups.begin(), groups.end(), entry.def->group) == groups.end()) groups.push_back(entry.def->group);
    }
    reg.plugins.erase(pit);
    // 本插件的 UiContributionStore 家族由 PluginManager::removePlugin（或 Bundle 的清理回调）负责；
    // 这里负责把被它遮蔽的其他插件条目按全局排序重新胜出
    for (SlotGroup group : groups) {
      auto part = recomputeSlotGroupLocked(reg, group);
      pending.insert(pending.end(), std::make_move_iterator(part.begin()), std::make_move_iterator(part.end()));
    }
    applyPendingSlotStores(pending);
  }
  publishPendingSlotChanges(pending);
}


}  // namespace dsh::plugin
