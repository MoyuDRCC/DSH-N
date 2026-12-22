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

namespace dsh::plugin {

namespace {

using proto::rpc::JsonRpcErrorException;

std::mutex& kvMutex() {
  static std::mutex mu;
  return mu;
}

nlohmann::json readKvStoreLocked(const std::filesystem::path& file) {
  std::ifstream in(compat::toNativeLongPath(file), std::ios::binary);
  if (!in.is_open()) return nlohmann::json::object();
  std::ostringstream ss;
  ss << in.rdbuf();
  try {
    auto j = nlohmann::json::parse(ss.str());
    return j.is_object() ? j : nlohmann::json::object();
  } catch (...) {
    return nlohmann::json::object();
  }
}

void requireAnyCap(const std::unordered_set<std::string>& caps,
                   std::initializer_list<std::string_view> accepted,
                   std::string_view primary_label) {
  for (auto c : accepted) {
    if (HostApiDispatcher::hasCapability(caps, c)) return;
  }
  throw JsonRpcErrorException(-32003, "Missing capability: " + std::string(primary_label));
}

std::string strParam(const nlohmann::json& params, const char* k, std::string_view fallback = {}) {
  if (!params.is_object()) return std::string(fallback);
  auto it = params.find(k);
  return (it != params.end() && it->is_string()) ? it->get<std::string>() : std::string(fallback);
}

int intParam(const nlohmann::json& params, const char* k, int fallback = 0) {
  if (!params.is_object()) return fallback;
  auto it = params.find(k);
  if (it == params.end()) return fallback;
  if (it->is_number_integer()) return it->get<int>();
  if (it->is_number_unsigned()) return static_cast<int>(it->get<uint64_t>());
  return fallback;
}

// 严格整数参数：数值必须落在 int 范围且不能是浮点/字符串，越界由调用方报 invalidParams
bool strictIntParam(const nlohmann::json& params, const char* k, int& out) {
  if (!params.is_object()) return true;
  auto it = params.find(k);
  if (it == params.end()) return true;
  if (it->is_number_unsigned()) {
    const uint64_t v = it->get<uint64_t>();
    if (v > static_cast<uint64_t>(std::numeric_limits<int>::max())) return false;
    out = static_cast<int>(v);
    return true;
  }
  if (it->is_number_integer()) {
    const int64_t v = it->get<int64_t>();
    if (v < std::numeric_limits<int>::min() || v > std::numeric_limits<int>::max()) return false;
    out = static_cast<int>(v);
    return true;
  }
  return false;
}

uint64_t uintParam(const nlohmann::json& params, const char* k, uint64_t fallback = 0) {
  if (!params.is_object()) return fallback;
  auto it = params.find(k);
  if (it == params.end()) return fallback;
  if (it->is_number_unsigned()) return it->get<uint64_t>();
  if (it->is_number_integer()) {
    const int64_t v = it->get<int64_t>();
    return v > 0 ? static_cast<uint64_t>(v) : fallback;
  }
  return fallback;
}

// ---- rc.4 SlotCore 等价的动态槽位注册表（作用于 DSH-N 声明式原生槽位） ----
// 证据：
//   packages/client/ui-slots/src/client/index.ts —— SlotCore.register / entriesOfSlot 的必填项、priority 冲突、排序与遮蔽规则；
//   packages/extensions/cordis-client-runner/src/client/slot-catalog.ts —— SlotMap 键与 cardinality（下表的 rc4_alias 列）；
//   packages/client/store/src/client/index.ts —— defineStore({ init, actions }) 的 Store seat 契约。
// DSH-N 原生槽位没有 React 组件，注册项即 UiContributionStore 已能渲染的可序列化条目；Store seat 的状态投影到条目字段上，
// 动作仍由插件脚本在自身运行时内执行，再经 dsh/host/slots/store_sync 把新状态回投宿主。

enum class SlotGroup {
  DynamicActions,
  ActivityActions,
  WorkspaceHeaderActions,
  CornerOverlays,
  HeaderBarItems,
  SessionBadges,
  WorkspaceMarks,
  SidebarGroupModes,
  SurfaceReact,
};

struct NativeSlotDef {
  std::string_view name;       // DSH-N 原生槽位键（UiContributionStore 的贡献家族）
  std::string_view rc4_alias;  // 可接受的 rc.4 SlotMap 键（空 = 无对应项，只接受 DSH-N 键）
  SlotGroup group;
  bool keyed;                  // true = rc.4 keyed（cell = key）；false = list/single/hoc/chain（cell = id）
  bool session_scope;          // rc.4 scope：session/session-maybe = true，root = false
  int card = 0;                // keyed==false 时的 rc.4 cardinality：0=list、1=single、2=hoc、3=chain
};

constexpr NativeSlotDef kNativeSlots[] = {
    {"composer.actions", "conversation.input.left", SlotGroup::DynamicActions, false, true},
    {"message.actions", "conversation.chat.assistant-actions", SlotGroup::DynamicActions, false, true},
    {"conversation.session.panel.activity.item.actions",
     "conversation.session.panel.activity.item.actions", SlotGroup::ActivityActions, true, true},
    {"sidebar.workspaces.header.action", "", SlotGroup::WorkspaceHeaderActions, false, false},
    {"chat.corner_overlay", "", SlotGroup::CornerOverlays, false, true},
    // 以下座位均由现有 UI 的贡献存储 getter 直接读取，动态注册投影回同一份 getter 字段
    {"chat.header_bar", "", SlotGroup::HeaderBarItems, false, false},
    {"sidebar.session.badges", "", SlotGroup::SessionBadges, false, true},
    {"workspace.mark", "", SlotGroup::WorkspaceMarks, false, false},
    {"sidebar.workspace_groups", "", SlotGroup::SidebarGroupModes, false, false},
    // React Slot Surface 的插件投放座位：条目 component 指向插件 web_root 下的 ESM 组件模块
    {"surface.plugin.page", "", SlotGroup::SurfaceReact, false, false},
    // 设置页插件分区（rc.4 settings.section，list / root scope）
    {"settings.section", "", SlotGroup::SurfaceReact, false, false},
    // rc.4 SlotMap 中其余 list / keyed 槽位（cordis-client-runner slot-catalog，基于 rc.4）：
    // React Slot Surface 可注册，在「插件 → 插槽」页渲染；主 UI 对应座位尚未一一接入。
    {"app-cast.overlay", "", SlotGroup::SurfaceReact, true, false},
    {"contextMenu.content", "", SlotGroup::SurfaceReact, true, false},
    {"contextMenu.icon", "", SlotGroup::SurfaceReact, true, false},
    {"conversation.chat.commandview", "", SlotGroup::SurfaceReact, true, true},
    {"conversation.chat.node", "", SlotGroup::SurfaceReact, true, true},
    {"conversation.chat.selection-actions", "", SlotGroup::SurfaceReact, false, true},
    {"conversation.chat.text-interaction", "", SlotGroup::SurfaceReact, true, true},
    {"conversation.chat.turnTail", "", SlotGroup::SurfaceReact, false, true},
    {"conversation.chat.user-actions", "", SlotGroup::SurfaceReact, false, true},
    {"conversation.composer.dock", "", SlotGroup::SurfaceReact, false, true},
    {"conversation.hero.options", "", SlotGroup::SurfaceReact, false, true},
    {"conversation.hero.workspace.mark", "", SlotGroup::SurfaceReact, false, true},
    {"conversation.input.dock", "", SlotGroup::SurfaceReact, false, true},
    {"conversation.input.model.options", "", SlotGroup::SurfaceReact, false, true},
    {"conversation.input.model.pane", "", SlotGroup::SurfaceReact, true, true},
    {"conversation.input.overlay", "", SlotGroup::SurfaceReact, false, true},
    {"conversation.input.right", "", SlotGroup::SurfaceReact, false, true},
    {"conversation.plan-review.actions", "", SlotGroup::SurfaceReact, false, true},
    {"conversation.session.header.actions", "", SlotGroup::SurfaceReact, false, true},
    {"conversation.session.header.utilities", "", SlotGroup::SurfaceReact, false, true},
    {"conversation.session.header.views.actions", "", SlotGroup::SurfaceReact, false, false},
    {"conversation.session.panel.activity.icon", "", SlotGroup::SurfaceReact, true, true},
    {"conversation.session.panel.activity.item.content", "", SlotGroup::SurfaceReact, true, true},
    {"conversation.session.panel.activity.item.details", "", SlotGroup::SurfaceReact, true, true},
    {"conversation.session.panel.activity.item.status", "", SlotGroup::SurfaceReact, true, true},
    {"conversation.session.panel.environment.row", "", SlotGroup::SurfaceReact, false, true},
    {"conversation.session.panel.section", "", SlotGroup::SurfaceReact, false, true},
    {"conversation.session.panel.section.actions", "", SlotGroup::SurfaceReact, true, true},
    {"conversation.user.text.node", "", SlotGroup::SurfaceReact, true, true},
    {"conversation.view", "", SlotGroup::SurfaceReact, false, true},
    {"deliverables.file.actions", "", SlotGroup::SurfaceReact, false, true},
    {"deliverables.review.file.actions", "", SlotGroup::SurfaceReact, false, true},
    {"devtools.bottom.tab", "", SlotGroup::SurfaceReact, false, false},
    {"forge.change-request.card.actions", "", SlotGroup::SurfaceReact, false, true},
    {"forge.changes.file.menu", "", SlotGroup::SurfaceReact, false, true},
    {"forge.changes.toolbar", "", SlotGroup::SurfaceReact, false, true},
    {"forge.diff.comment.actions", "", SlotGroup::SurfaceReact, false, true},
    {"forge.diff.line.annotation", "", SlotGroup::SurfaceReact, true, true},
    {"main", "", SlotGroup::SurfaceReact, true, false},
    {"plugins.add.actions", "", SlotGroup::SurfaceReact, false, false},
    {"plugins.bundle.activation", "", SlotGroup::SurfaceReact, true, false},
    {"plugins.bundle.config", "", SlotGroup::SurfaceReact, true, false},
    {"plugins.detail.actions", "", SlotGroup::SurfaceReact, false, false},
    {"plugins.detail.badge", "", SlotGroup::SurfaceReact, false, false},
    {"plugins.detail.section", "", SlotGroup::SurfaceReact, false, false},
    {"plugins.item", "", SlotGroup::SurfaceReact, false, false},
    {"plugins.item.control", "", SlotGroup::SurfaceReact, true, false},
    {"plugins.row.config", "", SlotGroup::SurfaceReact, true, false},
    {"plugins.section.detail", "", SlotGroup::SurfaceReact, true, false},
    {"plugins.tab", "", SlotGroup::SurfaceReact, false, false},
    {"settings.action", "", SlotGroup::SurfaceReact, false, false},
    {"settings.general.group", "", SlotGroup::SurfaceReact, false, false},
    {"settings.general.group.data.item", "", SlotGroup::SurfaceReact, false, false},
    {"settings.general.group.display.item", "", SlotGroup::SurfaceReact, false, false},
    {"settings.general.group.interaction.item", "", SlotGroup::SurfaceReact, false, false},
    {"settings.general.group.notifications.item", "", SlotGroup::SurfaceReact, false, false},
    {"settings.general.group.updates.item", "", SlotGroup::SurfaceReact, false, false},
    {"settings.general.item", "", SlotGroup::SurfaceReact, false, false},
    {"settings.models.footer", "", SlotGroup::SurfaceReact, false, false},
    {"settings.models.provider-card", "", SlotGroup::SurfaceReact, true, false},
    {"settings.onboarding", "", SlotGroup::SurfaceReact, false, false},
    {"settings.remoteConnection.extensions", "", SlotGroup::SurfaceReact, false, false},
    {"settings.section.icon", "", SlotGroup::SurfaceReact, false, false},
    {"shell.overlay", "", SlotGroup::SurfaceReact, false, false},
    {"sidebar.footer.action", "", SlotGroup::SurfaceReact, false, false},
    {"sidebar.panellist", "", SlotGroup::SurfaceReact, false, false},
    {"sidebar.panellist.actions", "", SlotGroup::SurfaceReact, false, false},
    {"sidebar.panellist.trailing", "", SlotGroup::SurfaceReact, false, false},
    {"sidebar.right.pane.tab", "", SlotGroup::SurfaceReact, true, true},
    {"sidebar.right.pane.tab.title", "", SlotGroup::SurfaceReact, true, true},
    {"sidebar.right.tab.document", "", SlotGroup::SurfaceReact, true, true},
    {"sidebar.right.tab.document.action", "", SlotGroup::SurfaceReact, true, true},
    {"sidebar.right.tab.document.actions", "", SlotGroup::SurfaceReact, false, true},
    {"sidebar.right.tab.document.office.pdf", "", SlotGroup::SurfaceReact, true, true},
    {"sidebar.right.tab.document.office.spreadsheet", "", SlotGroup::SurfaceReact, true, true},
    {"sidebar.right.tab.document.unpreviewable", "", SlotGroup::SurfaceReact, false, true},
    {"sidebar.right.tab.files.actions", "", SlotGroup::SurfaceReact, false, true},
    {"sidebar.right.tab.guide.actions", "", SlotGroup::SurfaceReact, false, false},
    {"sidebar.right.tab.guide.entry", "", SlotGroup::SurfaceReact, true, true},
    {"sidebar.right.tab.menu.item", "", SlotGroup::SurfaceReact, false, true},
    {"sidebar.session.row.hover", "", SlotGroup::SurfaceReact, false, false},
    {"sidebar.session.row.leading", "", SlotGroup::SurfaceReact, false, false},
    {"sidebar.session.row.trailing", "", SlotGroup::SurfaceReact, false, false},
    {"sidebar.workspaces.session.menu.item", "", SlotGroup::SurfaceReact, false, false},
    {"sidebar.workspaces.session.row.action", "", SlotGroup::SurfaceReact, false, false},
    {"tool.call.toolview", "", SlotGroup::SurfaceReact, true, true},
    {"tool.view.cordis", "", SlotGroup::SurfaceReact, true, true},
    {"workspace.toast", "", SlotGroup::SurfaceReact, true, false},
    // rc.4 SlotMap 中的 single / hoc / chain 槽位（cordis-client-runner slot-catalog 其余 63 项）
    {"connectors.custom", "", SlotGroup::SurfaceReact, false, false, 1},
    {"conversation.approval.detail", "", SlotGroup::SurfaceReact, false, true, 1},
    {"conversation.chat.aside", "", SlotGroup::SurfaceReact, false, true, 1},
    {"conversation.chat.flow", "", SlotGroup::SurfaceReact, false, true, 1},
    {"conversation.chat.markdown.fence", "", SlotGroup::SurfaceReact, false, true, 2},
    {"conversation.chat.message.images", "", SlotGroup::SurfaceReact, false, true, 1},
    {"conversation.chat.reasoning.body", "", SlotGroup::SurfaceReact, false, true, 1},
    {"conversation.chat.user.before", "", SlotGroup::SurfaceReact, false, true, 3},
    {"conversation.chat.user.images", "", SlotGroup::SurfaceReact, false, true, 1},
    {"conversation.composer", "", SlotGroup::SurfaceReact, false, true, 3},
    {"conversation.composer.bar", "", SlotGroup::SurfaceReact, false, true, 1},
    {"conversation.header", "", SlotGroup::SurfaceReact, false, true, 1},
    {"conversation.header.leading", "", SlotGroup::SurfaceReact, false, false, 1},
    {"conversation.hero.agentPreset", "", SlotGroup::SurfaceReact, false, true, 1},
    {"conversation.hero.brand.mark", "", SlotGroup::SurfaceReact, false, false, 1},
    {"conversation.hero.frame", "", SlotGroup::SurfaceReact, false, false, 2},
    {"conversation.hero.headline", "", SlotGroup::SurfaceReact, false, false, 2},
    {"conversation.hero.workspace", "", SlotGroup::SurfaceReact, false, false, 1},
    {"conversation.hero.workspace.directoryFlow", "", SlotGroup::SurfaceReact, false, false, 1},
    {"conversation.input.activity", "", SlotGroup::SurfaceReact, false, true, 1},
    {"conversation.input.attachments", "", SlotGroup::SurfaceReact, false, true, 1},
    {"conversation.input.model", "", SlotGroup::SurfaceReact, false, true, 1},
    {"conversation.input.model.label", "", SlotGroup::SurfaceReact, false, true, 1},
    {"conversation.input.model.teamIcon", "", SlotGroup::SurfaceReact, false, true, 1},
    {"conversation.input.permission", "", SlotGroup::SurfaceReact, false, true, 1},
    {"conversation.input.placeholder", "", SlotGroup::SurfaceReact, false, true, 3},
    {"conversation.input.plan", "", SlotGroup::SurfaceReact, false, true, 1},
    {"conversation.session", "", SlotGroup::SurfaceReact, false, true, 1},
    {"conversation.session.header", "", SlotGroup::SurfaceReact, false, true, 1},
    {"conversation.session.header.corner", "", SlotGroup::SurfaceReact, false, true, 1},
    {"conversation.session.header.lineage", "", SlotGroup::SurfaceReact, false, true, 1},
    {"conversation.trajectory.images", "", SlotGroup::SurfaceReact, false, true, 1},
    {"forge.review.conversation", "", SlotGroup::SurfaceReact, false, true, 1},
    {"main.conversation", "", SlotGroup::SurfaceReact, false, true, 1},
    {"rightbar", "", SlotGroup::SurfaceReact, false, false, 1},
    {"rightbar.session", "", SlotGroup::SurfaceReact, false, true, 1},
    {"root", "", SlotGroup::SurfaceReact, false, false, 1},
    {"settings.close", "", SlotGroup::SurfaceReact, false, false, 1},
    {"settings.header", "", SlotGroup::SurfaceReact, false, false, 1},
    {"settings.launcher", "", SlotGroup::SurfaceReact, false, false, 1},
    {"settings.launcher.notifications", "", SlotGroup::SurfaceReact, false, false, 1},
    {"settings.models.sign-in", "", SlotGroup::SurfaceReact, false, false, 1},
    {"settings.notice", "", SlotGroup::SurfaceReact, false, false, 1},
    {"settings.remoteConnection.content", "", SlotGroup::SurfaceReact, false, false, 1},
    {"settings.trigger", "", SlotGroup::SurfaceReact, false, false, 1},
    {"shell.bottom", "", SlotGroup::SurfaceReact, false, false, 1},
    {"shell.leading", "", SlotGroup::SurfaceReact, false, false, 1},
    {"shell.quota-notice", "", SlotGroup::SurfaceReact, false, false, 3},
    {"sidebar", "", SlotGroup::SurfaceReact, false, false, 1},
    {"sidebar.brand.mark", "", SlotGroup::SurfaceReact, false, false, 1},
    {"sidebar.brand.name", "", SlotGroup::SurfaceReact, false, false, 1},
    {"sidebar.chat.conversation", "", SlotGroup::SurfaceReact, false, true, 1},
    {"sidebar.right.tab.document.office.native", "", SlotGroup::SurfaceReact, false, true, 1},
    {"sidebar.right.tab.document.office.native.action", "", SlotGroup::SurfaceReact, false, true, 1},
    {"sidebar.right.tab.guide", "", SlotGroup::SurfaceReact, false, true, 3},
    {"sidebar.session.action", "", SlotGroup::SurfaceReact, false, false, 2},
    {"sidebar.settings", "", SlotGroup::SurfaceReact, false, false, 1},
    {"sidebar.toggle.badge", "", SlotGroup::SurfaceReact, false, false, 1},
    {"sidebar.workspaces", "", SlotGroup::SurfaceReact, false, false, 1},
    {"sidebar.workspaces.directoryFlow", "", SlotGroup::SurfaceReact, false, false, 1},
    {"sidechat.conversation", "", SlotGroup::SurfaceReact, false, true, 1},
    {"tool.call.images", "", SlotGroup::SurfaceReact, false, true, 1},
    {"workspace.picker.directoryFlow", "", SlotGroup::SurfaceReact, false, false, 1},
};

const NativeSlotDef* findNativeSlot(std::string_view raw_name) {
  for (const auto& def : kNativeSlots) {
    if (def.name == raw_name) return &def;
    if (!def.rc4_alias.empty() && def.rc4_alias == raw_name) return &def;
  }
  return nullptr;
}

struct SlotEntry {
  uint64_t id = 0;                 // 注册句柄（disposer 凭此注销）
  std::string plugin_id;
  const NativeSlotDef* def = nullptr;
  std::string cell_id;             // list 的 id（keyed 时可空）
  std::string cell_key;            // keyed 的 key（= activityId）
  int order = 0;
  int priority = 0;
  uint64_t seq = 0;                // 注册顺序：同 priority 的稳定 tie-break
  nlohmann::json item = nlohmann::json::object();  // 声明式条目（已剔除注册字段）
  bool has_seat = false;
  uint64_t seat = 0;
};

struct SeatPin {
  bool session_scope = true;
  int refs = 0;
  nlohmann::json state = nlohmann::json::object();
  std::vector<std::string> actions;
};

struct PluginSlotTable {
  std::vector<SlotEntry> entries;
  std::unordered_map<uint64_t, SeatPin> seats;
  // 全局遮蔽：其他插件注册/注销/停用后要给本插件重投影，故保留其最近的宿主上下文引用
  std::shared_ptr<ServiceRegistry> services;
  std::shared_ptr<EventBus> bus;
  // 已投影过的组位：本插件在该组已无胜出条目时负责投空载荷，清掉自己残留在（单插件）store 里的旧家族
  uint32_t projected_mask = 0;
};

constexpr uint32_t slotGroupBit(SlotGroup group) { return 1u << static_cast<uint32_t>(group); }

struct SlotCleanupHook {
  std::weak_ptr<EventBus> bus;  // 以弱引用辨认总线：旧管理器销毁后同地址的新总线不会被误判为已挂接
  std::string plugin_id;
  Subscription on_will_disable;
  Subscription on_state_changed;
};

struct SlotRegistry {
  std::mutex mu;
  uint64_t next_entry_id = 1;
  uint64_t next_seq = 1;
  std::unordered_map<std::string, PluginSlotTable> plugins;
  std::vector<std::unique_ptr<SlotCleanupHook>> hooks;
};

SlotRegistry& slotRegistry() {
  static SlotRegistry registry;
  return registry;
}

// Store seat 状态覆盖在静态条目之上；身份字段在投影时再回写，状态不能篡改 cell 归属
nlohmann::json effectiveEntryItem(const SlotEntry& entry, const PluginSlotTable& table) {
  nlohmann::json item = entry.item.is_object() ? entry.item : nlohmann::json::object();
  if (entry.has_seat) {
    auto sit = table.seats.find(entry.seat);
    if (sit != table.seats.end() && sit->second.state.is_object()) {
      for (auto it = sit->second.state.begin(); it != sit->second.state.end(); ++it) item[it.key()] = it.value();
    }
  }
  return item;
}

struct PendingSlotApply {
  std::shared_ptr<ServiceRegistry> services;
  std::shared_ptr<EventBus> bus;
  std::string plugin_id;
  nlohmann::json payload;
};

// 写 store 必须仍在注册表锁内完成：全局胜出者由所有插件共同决定，若解锁后再写，
// 另一个插件的并发注册可能先用更新的投影覆盖 store，本线程随后又把旧快照写回去。
void applyPendingSlotStores(std::vector<PendingSlotApply>& pending) {
  for (auto& p : pending) {
    if (auto store = p.services ? p.services->get<UiContributionStore>() : nullptr) {
      store->applyContributionPayload(p.plugin_id, p.payload);
    }
  }
}

// UI 通知在释放注册表锁之后发出（订阅者可能重入注册表）；订阅者只读 store 的最新快照。
void publishPendingSlotChanges(const std::vector<PendingSlotApply>& pending) {
  for (const auto& p : pending) {
    if (p.bus) p.bus->publish(PluginContributionChangedEvent{p.plugin_id});
  }
}

nlohmann::json slotGroupPayload(SlotGroup group, const std::vector<nlohmann::json>& items) {
  nlohmann::json arr = nlohmann::json::array();
  for (const auto& it : items) arr.push_back(it);
  // 动态注册投影写独立家族（registered*），与旧 dsh.slots.contribute 的快照家族（actions / …）分开，互不清空
  switch (group) {
    case SlotGroup::DynamicActions: return {{"registeredActions", std::move(arr)}};
    case SlotGroup::ActivityActions: return {{"registeredActivityActions", std::move(arr)}};
    case SlotGroup::WorkspaceHeaderActions: return {{"registeredWorkspaceHeaderActions", std::move(arr)}};
    case SlotGroup::CornerOverlays: return {{"registeredCornerOverlays", std::move(arr)}};
    case SlotGroup::HeaderBarItems: return {{"registeredHeaderBarItems", std::move(arr)}};
    case SlotGroup::SessionBadges: return {{"registeredSessionBadges", std::move(arr)}};
    case SlotGroup::WorkspaceMarks: return {{"registeredWorkspaceMarks", std::move(arr)}};
    case SlotGroup::SidebarGroupModes: return {{"registeredSidebarGroups", std::move(arr)}};
    case SlotGroup::SurfaceReact: return {{"registeredSurfaceEntries", std::move(arr)}};
  }
  return nlohmann::json::object();
}

// 按 rc.4 SlotCore 的全局注册表语义重算一个组：条目来自所有插件（同 cell 同 priority 的冲突在注册时已全局拒绝），
// 先按 priority 升序（list 再按 order 升序）并以全局注册顺序 seq 兜底排序，每个 (槽位, cell) 取首个胜出者；
// cell 去重键含槽位名：composer.actions 与 message.actions 的同名 id 是两个独立 cell，不会互相吞掉。
// 胜出者只保留在其所属插件的载荷里；被跨插件遮蔽的条目不再投影，胜出者注销/停用后自动恢复。
// 受影响插件 = 本组有存活条目的插件 + 此前投影过本组但本次已无胜出者的插件（给它们投空载荷清旧家族）。
std::vector<PendingSlotApply> recomputeSlotGroupLocked(SlotRegistry& reg, SlotGroup group) {
  struct Candidate {
    PluginSlotTable* table;
    const SlotEntry* entry;
  };
  std::vector<Candidate> all;
  for (auto& [plugin_id, table] : reg.plugins) {
    for (const auto& entry : table.entries) {
      if (entry.def && entry.def->group == group) all.push_back({&table, &entry});
    }
  }
  const bool list_like = group != SlotGroup::ActivityActions;
  std::stable_sort(all.begin(), all.end(), [list_like](const Candidate& a, const Candidate& b) {
    if (a.entry->priority != b.entry->priority) return a.entry->priority < b.entry->priority;
    if (list_like && a.entry->order != b.entry->order) return a.entry->order < b.entry->order;
    return a.entry->seq < b.entry->seq;
  });

  std::vector<std::string> winner_order;
  std::unordered_map<std::string, std::vector<nlohmann::json>> winners;
  std::unordered_set<std::string> seen_cells;
  for (const Candidate& cand : all) {
    const SlotEntry& entry = *cand.entry;
    std::string cell_key(entry.def->name);
    cell_key.push_back('\x1f');
    cell_key.append(group == SlotGroup::ActivityActions ? entry.cell_key : entry.cell_id);
    if (!seen_cells.insert(std::move(cell_key)).second) continue;
    nlohmann::json item = effectiveEntryItem(entry, *cand.table);
    switch (group) {
      case SlotGroup::DynamicActions:
        item["slot"] = entry.def->name == "composer.actions" ? "composer" : "message";
        item["id"] = entry.cell_id;
        break;
      case SlotGroup::ActivityActions:
        item["activityId"] = entry.cell_key;
        item["id"] = entry.cell_id.empty() ? entry.cell_key : entry.cell_id;
        item["order"] = entry.order;
        break;
      case SlotGroup::WorkspaceHeaderActions:
        item["id"] = entry.cell_id;
        item["order"] = entry.order;
        break;
      case SlotGroup::CornerOverlays:
        item["id"] = entry.cell_id;
        break;
      case SlotGroup::HeaderBarItems:
      case SlotGroup::SessionBadges:
      case SlotGroup::WorkspaceMarks:
      case SlotGroup::SidebarGroupModes:
      case SlotGroup::SurfaceReact:
        item["id"] = entry.cell_id;
        break;
    }
    // 全局排序键随条目投影给 store：getter 跨插件按 (priority, order, seq) 全局排序，不再按 plugin_order 分组
    item["priority"] = entry.priority;
    item["order"] = entry.order;
    item["seq"] = entry.seq;
    auto& own = winners[entry.plugin_id];
    if (own.empty()) winner_order.push_back(entry.plugin_id);
    own.push_back(std::move(item));
  }

  std::vector<std::string> affected = winner_order;
  for (const auto& [plugin_id, table] : reg.plugins) {
    if ((table.projected_mask & slotGroupBit(group)) == 0) continue;
    if (std::find(affected.begin(), affected.end(), plugin_id) == affected.end()) affected.push_back(plugin_id);
  }

  static const std::vector<nlohmann::json> kNoItems;
  std::vector<PendingSlotApply> pending;
  pending.reserve(affected.size());
  for (const std::string& plugin_id : affected) {
    auto tit = reg.plugins.find(plugin_id);
    if (tit == reg.plugins.end()) continue;
    PluginSlotTable& table = tit->second;
    auto wit = winners.find(plugin_id);
    const bool has_winners = wit != winners.end() && !wit->second.empty();
    pending.push_back(PendingSlotApply{table.services, table.bus, plugin_id,
                                       slotGroupPayload(group, has_winners ? wit->second : kNoItems)});
    if (has_winners) table.projected_mask |= slotGroupBit(group);
    else table.projected_mask &= ~slotGroupBit(group);
  }
  return pending;
}

// 首次动态注册时挂接停用/失败回收钩子：插件被停用、重启、卸载或运行时失败后其动态槽位随之消失
void ensureSlotCleanupHooks(const HostApiDispatcher::Context& ctx) {
  if (!ctx.bus) return;
  auto& reg = slotRegistry();
  std::scoped_lock lk(reg.mu);
  // 旧管理器销毁后其弱引用失效；回收过期钩子，避免反复重建宿主的长期进程无限累积
  reg.hooks.erase(std::remove_if(reg.hooks.begin(), reg.hooks.end(),
                                 [](const std::unique_ptr<SlotCleanupHook>& h) {
                                   return !h || h->bus.expired();
                                 }),
                  reg.hooks.end());
  for (const auto& hook : reg.hooks) {
    if (hook && hook->plugin_id == ctx.plugin_id && hook->bus.lock().get() == ctx.bus.get()) return;
  }
  auto hook = std::make_unique<SlotCleanupHook>();
  hook->bus = ctx.bus;
  hook->plugin_id = ctx.plugin_id;
  const std::string pid = ctx.plugin_id;
  hook->on_will_disable = ctx.bus->subscribe<PluginWillDisableEvent>([pid](const PluginWillDisableEvent& ev) {
    if (ev.plugin_id == pid) HostApiDispatcher::clearSlotsForPlugin(pid);
  });
  hook->on_state_changed = ctx.bus->subscribe<PluginStateChangedEvent>([pid](const PluginStateChangedEvent& ev) {
    if (ev.plugin_id == pid && (ev.state == PluginState::Failed || ev.state == PluginState::Disabled)) {
      HostApiDispatcher::clearSlotsForPlugin(pid);
    }
  });
  reg.hooks.push_back(std::move(hook));
}

}  // namespace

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

nlohmann::json HostApiDispatcher::dispatchRequest(const Context& ctx,
                                                  std::string_view method,
                                                  const nlohmann::json& params,
                                                  std::stop_token stop) {
  // 0) rc.4 SlotCore 等价的动态槽位注册 / 注销 / store 同步 / 自省（不依赖桌面 host actions，无头环境同样可用）
  if (method == "dsh/host/slots/register") return registerSlot(ctx, params);
  if (method == "dsh/host/slots/unregister") {
    const uint64_t id = uintParam(params, "id", 0);
    if (id == 0) throw JsonRpcErrorException::invalidParams("id is required");
    return unregisterSlot(ctx, id);
  }
  if (method == "dsh/host/slots/store_sync") {
    return syncSlotStore(ctx, uintParam(params, "seat", 0), params.is_object() && params.contains("state") ? params["state"] : nlohmann::json::object());
  }
  if (method == "dsh/host/slots/list") return listSlots(ctx);
  if (method == "dsh/host/slots/declarations") {
    requireAnyCap(ctx.capabilities, {"ui_contributions"}, "ui_contributions");
    return listDeclaredSlots();
  }

  // 1) storage_kv：不依赖桌面 UI，无头 CLI 与桌面端通用（严格限定在插件专属 data_dir/kv.json）
  if (method == "dsh/host/kv_get" || method == "dsh/host/kv_set" ||
      method == "dsh/host/kv_delete" || method == "dsh/host/kv_keys") {
    requireAnyCap(ctx.capabilities, {"storage_kv"}, "storage_kv");
    if (ctx.data_dir.empty()) {
      throw JsonRpcErrorException(-32001, "Plugin data directory unavailable");
    }
    const std::filesystem::path kv_file = ctx.data_dir / "kv.json";
    std::scoped_lock lk(kvMutex());
    auto store = readKvStoreLocked(kv_file);
    if (method == "dsh/host/kv_keys") {
      nlohmann::json keys = nlohmann::json::array();
      for (auto it = store.begin(); it != store.end(); ++it) keys.push_back(it.key());
      return {{"keys", std::move(keys)}};
    }
    const std::string key = strParam(params, "key");
    if (key.empty() || key.size() > 256) {
      throw JsonRpcErrorException::invalidParams("key is required (<=256 chars)");
    }
    if (method == "dsh/host/kv_get") {
      auto it = store.find(key);
      return {{"found", it != store.end()}, {"value", it != store.end() ? *it : nlohmann::json(nullptr)}};
    }
    if (method == "dsh/host/kv_delete") {
      const bool removed = store.erase(key) > 0;
      if (removed) {
        std::error_code ec;
        std::filesystem::create_directories(ctx.data_dir, ec);
        auto wr = compat::writeFileAtomic(kv_file, store.dump(2) + "\n", false);
        if (!wr) throw JsonRpcErrorException::internalError(wr.error().message);
      }
      return {{"ok", true}, {"removed", removed}};
    }
    // kv_set
    if (!params.is_object() || !params.contains("value")) {
      throw JsonRpcErrorException::invalidParams("value is required");
    }
    store[key] = params["value"];
    const std::string dumped = store.dump(2) + "\n";
    if (dumped.size() > 4u * 1024u * 1024u) {
      throw JsonRpcErrorException(-32004, "Plugin KV store exceeded 4MB quota");
    }
    std::error_code ec;
    std::filesystem::create_directories(ctx.data_dir, ec);
    auto wr = compat::writeFileAtomic(kv_file, dumped, false);
    if (!wr) throw JsonRpcErrorException::internalError(wr.error().message);
    return {{"ok", true}};
  }

  // 2) 会话命名空间自定义事件写入（无头/桌面通用）
  if (method == "dsh/host/emit_plugin_event") {
    requireAnyCap(ctx.capabilities, {"host_sessions"}, "host_sessions");
    const std::string sid = strParam(params, "sessionId");
    const std::string ev_name = strParam(params, "eventName");
    if (sid.empty() || ev_name.empty()) {
      throw JsonRpcErrorException::invalidParams("sessionId and eventName are required");
    }
    if (!ctx.session_mgr) {
      throw JsonRpcErrorException(-32001, "SessionManager unavailable");
    }
    auto live = ctx.session_mgr->findLiveSession(sid);
    if (!live) {
      throw JsonRpcErrorException(-32002, "Session is not live-attached: " + sid);
    }
    nlohmann::json data = (params.is_object() && params.contains("data")) ? params["data"] : nlohmann::json::object();
    auto r = live->appendPluginEvent(ctx.plugin_id, ev_name, std::move(data));
    if (!r) throw JsonRpcErrorException::internalError(r.error().message);
    return {{"ok", true}};
  }

  // 2b) 只读会话事件读取（headless 可用）：不依赖桌面 host actions
  if (method == "dsh/host/get_session_events") {
    requireAnyCap(ctx.capabilities, {"session_events", "host_sessions"}, "session_events");
    const std::string sid = strParam(params, "sessionId");
    if (sid.empty()) throw JsonRpcErrorException::invalidParams("sessionId is required");
    // afterSeq 可选游标，默认 -1（从头包含 seq=0 的事件；DSH-N 的 seq 从 0 起，0 是合法事件号）。
    int64_t after_seq = -1;
    if (params.is_object() && params.contains("afterSeq")) {
      const auto& a = params["afterSeq"];
      if (a.is_number_unsigned()) {
        const uint64_t v = a.get<uint64_t>();
        if (v > static_cast<uint64_t>(std::numeric_limits<int64_t>::max())) {
          throw JsonRpcErrorException::invalidParams("afterSeq is out of range");
        }
        after_seq = static_cast<int64_t>(v);
      } else if (a.is_number_integer()) {
        after_seq = a.get<int64_t>();
      } else {
        throw JsonRpcErrorException::invalidParams("afterSeq must be an integer");
      }
      if (after_seq < -1) throw JsonRpcErrorException::invalidParams("afterSeq must be >= -1");
    }
    int limit = 100;
    if (!strictIntParam(params, "limit", limit) || limit <= 0 || limit > 500) {
      throw JsonRpcErrorException::invalidParams("limit must be an integer in 1..500");
    }
    if (!ctx.session_mgr) throw JsonRpcErrorException(-32001, "SessionManager unavailable");
    auto events = ctx.session_mgr->readKnownSessionEventsChecked(sid);
    if (!events) throw JsonRpcErrorException(-32002, events.error().message);
    nlohmann::json arr = nlohmann::json::array();
    size_t matched = 0;
    for (const auto& ev : events.value()) {
      if (after_seq >= 0 && ev.seq <= static_cast<uint64_t>(after_seq)) continue;
      ++matched;
      if (static_cast<int>(arr.size()) >= limit) continue;
      arr.push_back(compat::SessionStore::serializeEvent(ev));
    }
    return {{"sessionId", sid},
            {"events", std::move(arr)},
            {"hasMore", matched > static_cast<size_t>(limit)}};
  }

  // 2c) rc.4 workspaceFiles 只读文件接口与 session.search（headless 也可用，不依赖桌面 host actions）
  if (method.starts_with("dsh/host/workspace_files/") || method.starts_with("dsh/host/workspaceFiles/")) {
    requireAnyCap(ctx.capabilities, {"host_workspaces"}, "host_workspaces");
    const std::string action(method.substr(method.rfind('/') + 1));
    return host_query::workspaceFiles(ctx.session_mgr, action, params);
  }
  if (method == "dsh/host/session/search") {
    requireAnyCap(ctx.capabilities, {"host_sessions"}, "host_sessions");
    return host_query::searchSessions(ctx.session_mgr, params);
  }

  auto host_actions = ctx.services ? ctx.services->get<ExternalPluginHostActions>() : nullptr;
  if (!host_actions) {
    throw JsonRpcErrorException(-32001, "Desktop host actions unavailable");
  }

  // 3) host_sessions（兼容既有 host_navigation 对 open_session 的授权）
  if (method == "dsh/host/open_session") {
    requireAnyCap(ctx.capabilities, {"host_sessions", "host_navigation"}, "host_sessions");
    const std::string sid = strParam(params, "sessionId");
    if (sid.empty()) throw JsonRpcErrorException::invalidParams("sessionId is required");
    auto r = host_actions->openSession(sid);
    if (!r) throw JsonRpcErrorException::internalError(r.error().message);
    return {{"ok", true}};
  }
  if (method == "dsh/host/list_sessions") {
    requireAnyCap(ctx.capabilities, {"host_sessions"}, "host_sessions");
    auto r = host_actions->listSessions(params.is_object() ? params : nlohmann::json::object());
    if (!r) throw JsonRpcErrorException::internalError(r.error().message);
    return r.value();
  }
  if (method == "dsh/host/get_active_session") {
    requireAnyCap(ctx.capabilities, {"host_sessions"}, "host_sessions");
    auto r = host_actions->getActiveSession();
    if (!r) throw JsonRpcErrorException::internalError(r.error().message);
    return r.value();
  }
  if (method == "dsh/host/create_session" || method == "dsh/host/create_session_in_workspace") {
    requireAnyCap(ctx.capabilities, {"host_sessions", "host_workspaces"}, "host_sessions");
    const std::string ws = strParam(params, "workspacePath", strParam(params, "path"));
    auto r = host_actions->createSessionInWorkspace(ws);
    if (!r) throw JsonRpcErrorException::internalError(r.error().message);
    return {{"ok", true}};
  }
  if (method == "dsh/host/archive_session") {
    requireAnyCap(ctx.capabilities, {"host_sessions"}, "host_sessions");
    const std::string sid = strParam(params, "sessionId");
    if (sid.empty()) throw JsonRpcErrorException::invalidParams("sessionId is required");
    const bool archived = params.is_object() ? params.value("archived", true) : true;
    auto r = host_actions->archiveSession(sid, archived);
    if (!r) throw JsonRpcErrorException::internalError(r.error().message);
    return {{"ok", true}};
  }
  if (method == "dsh/host/pin_session") {
    requireAnyCap(ctx.capabilities, {"host_sessions"}, "host_sessions");
    const std::string sid = strParam(params, "sessionId");
    if (sid.empty()) throw JsonRpcErrorException::invalidParams("sessionId is required");
    const bool pinned = params.is_object() ? params.value("pinned", true) : true;
    auto r = host_actions->pinSession(sid, pinned);
    if (!r) throw JsonRpcErrorException::internalError(r.error().message);
    return {{"ok", true}};
  }
  if (method == "dsh/host/rename_session") {
    requireAnyCap(ctx.capabilities, {"host_sessions"}, "host_sessions");
    const std::string sid = strParam(params, "sessionId");
    const std::string title = strParam(params, "title");
    if (sid.empty() || title.empty()) throw JsonRpcErrorException::invalidParams("sessionId and title are required");
    auto r = host_actions->renameSession(sid, title);
    if (!r) throw JsonRpcErrorException::internalError(r.error().message);
    return {{"ok", true}};
  }
  if (method == "dsh/host/get_host_event_snapshot") {
    requireAnyCap(ctx.capabilities, {"host_sessions", "host_workspaces"}, "host_sessions");
    const std::string topic = strParam(params, "topic");
    if (topic.empty()) throw JsonRpcErrorException::invalidParams("topic is required");
    auto snap = host_actions->getHostEventSnapshot(topic);
    if (!snap) return {{"found", false}, {"topic", topic}};
    return {{"found", true}, {"topic", topic}, {"snapshot", *snap}};
  }

  // 4) host_ui（兼容既有 host_navigation 与 host_save_file）
  if (method == "dsh/host/open_file") {
    requireAnyCap(ctx.capabilities, {"host_ui", "host_navigation"}, "host_ui");
    const std::string p = strParam(params, "path");
    const size_t line = params.is_object() ? params.value("line", size_t{0}) : 0;
    if (p.empty()) throw JsonRpcErrorException::invalidParams("path is required");
    auto r = host_actions->openFile(p, line);
    if (!r) throw JsonRpcErrorException::internalError(r.error().message);
    return {{"ok", true}};
  }
  if (method == "dsh/host/save_file") {
    requireAnyCap(ctx.capabilities, {"host_ui", "host_save_file"}, "host_ui");
    const std::string fname = strParam(params, "defaultName", "export.txt");
    const std::string mime = strParam(params, "mimeType", "text/plain");
    const std::string content = strParam(params, "content");
    auto r = host_actions->saveFileWithDialog(fname, mime, content);
    if (!r) return {{"cancelled", r.error().domain == ErrorDomain::Cancelled}, {"error", r.error().message}};
    return {{"ok", true}, {"path", r.value()}};
  }
  if (method == "dsh/host/ui/show_quick_pick") {
    requireAnyCap(ctx.capabilities, {"host_ui"}, "host_ui");
    auto r = host_actions->showQuickPick(ctx.plugin_id, params.is_object() ? params : nlohmann::json::object(), stop);
    if (!r) {
      if (r.error().code == "MODAL_BUSY") throw JsonRpcErrorException(-32010, r.error().message);
      return {{"cancelled", true}, {"error", r.error().message}};
    }
    return r.value();
  }
  if (method == "dsh/host/ui/show_form_modal") {
    requireAnyCap(ctx.capabilities, {"host_ui"}, "host_ui");
    auto r = host_actions->showFormModal(ctx.plugin_id, params.is_object() ? params : nlohmann::json::object(), stop);
    if (!r) {
      if (r.error().code == "MODAL_BUSY") throw JsonRpcErrorException(-32010, r.error().message);
      return {{"cancelled", true}, {"error", r.error().message}};
    }
    return r.value();
  }
  if (method == "dsh/host/ui/show_confirm") {
    requireAnyCap(ctx.capabilities, {"host_ui"}, "host_ui");
    auto r = host_actions->showConfirm(ctx.plugin_id, params.is_object() ? params : nlohmann::json::object(), stop);
    if (!r) {
      if (r.error().code == "MODAL_BUSY") throw JsonRpcErrorException(-32010, r.error().message);
      return {{"confirmed", false}, {"cancelled", true}, {"error", r.error().message}};
    }
    return r.value();
  }
  if (method == "dsh/host/ui/navigate_page") {
    requireAnyCap(ctx.capabilities, {"host_ui", "host_navigation"}, "host_ui");
    const std::string pid = strParam(params, "pageId");
    if (pid.empty()) throw JsonRpcErrorException::invalidParams("pageId is required");
    auto r = host_actions->navigatePage(pid);
    if (!r) throw JsonRpcErrorException::internalError(r.error().message);
    return {{"ok", true}};
  }
  if (method == "dsh/host/ui/open_dock_tab") {
    requireAnyCap(ctx.capabilities, {"host_ui", "host_navigation"}, "host_ui");
    const std::string kind = strParam(params, "kind");
    const std::string title = strParam(params, "title");
    if (kind.empty()) throw JsonRpcErrorException::invalidParams("kind is required");
    auto r = host_actions->openDockTab(kind, title);
    if (!r) throw JsonRpcErrorException::internalError(r.error().message);
    return {{"ok", true}};
  }
  if (method == "dsh/host/ui/open_overlay") {
    requireAnyCap(ctx.capabilities, {"host_ui"}, "host_ui");
    const std::string oid = strParam(params, "overlayId", "default");
    auto r = host_actions->openOverlay(ctx.plugin_id, oid);
    if (!r) throw JsonRpcErrorException::internalError(r.error().message);
    return {{"ok", true}};
  }
  if (method == "dsh/host/ui/open_external") {
    requireAnyCap(ctx.capabilities, {"host_ui"}, "host_ui");
    const std::string url = strParam(params, "url");
    if (url.empty()) throw JsonRpcErrorException::invalidParams("url is required");
    auto r = host_actions->openExternal(url);
    if (!r) throw JsonRpcErrorException::internalError(r.error().message);
    return {{"ok", true}};
  }
  if (method == "dsh/host/ui/get_theme") {
    requireAnyCap(ctx.capabilities, {"host_ui"}, "host_ui");
    auto r = host_actions->getUiContext();
    if (!r) throw JsonRpcErrorException::internalError(r.error().message);
    const bool dark = r.value().value("darkTheme", false);
    const std::string id = dark ? "dark" : "light";
    const std::string preference = r.value().value("themePreference", id);
    const uint64_t revision = r.value().value("revision", uint64_t{0});
    return {{"preference", preference.empty() ? id : preference},
            {"active", {{"id", id}, {"colorScheme", id}}},
            {"revision", revision}};
  }
  if (method == "dsh/host/ui/get_locale") {
    requireAnyCap(ctx.capabilities, {"host_ui"}, "host_ui");
    auto r = host_actions->getUiContext();
    if (!r) throw JsonRpcErrorException::internalError(r.error().message);
    const std::string language = r.value().value("language", std::string());
    std::string active = language.empty() ? (r.value().value("english", false) ? "en" : "zh") : language;
    if (const auto sep = active.find_first_of("-_"); sep != std::string::npos) active.resize(sep);
    nlohmann::json locales = nlohmann::json::array();
    for (const char* id : {"zh", "en", "ja", "es", "fr", "de", "ru", "pt"}) locales.push_back({{"id", id}});
    const uint64_t revision = r.value().value("revision", uint64_t{0});
    return {{"active", active},
            {"preference", language.empty() ? active : language},
            {"locales", std::move(locales)},
            {"revision", revision}};
  }
  if (method == "dsh/host/ui/open_settings") {
    requireAnyCap(ctx.capabilities, {"host_ui"}, "host_ui");
    auto r = host_actions->openSettings();
    if (!r) throw JsonRpcErrorException::internalError(r.error().message);
    return {{"ok", true}};
  }
  if (method == "dsh/host/clipboard/read_text") {
    requireAnyCap(ctx.capabilities, {"host_ui"}, "host_ui");
    auto r = host_actions->readClipboardText();
    if (!r) throw JsonRpcErrorException(-32002, r.error().message);
    return {{"text", r.value()}};
  }
  if (method == "dsh/host/clipboard/write_text") {
    requireAnyCap(ctx.capabilities, {"host_ui"}, "host_ui");
    if (!params.is_object() || !params.contains("text") || !params["text"].is_string()) {
      throw JsonRpcErrorException::invalidParams("text is required");
    }
    auto r = host_actions->writeClipboardText(params["text"].get<std::string>());
    if (!r) throw JsonRpcErrorException(-32002, r.error().message);
    return {{"ok", true}};
  }

  // 5) host_workspaces
  if (method == "dsh/host/list_workspaces") {
    requireAnyCap(ctx.capabilities, {"host_workspaces"}, "host_workspaces");
    auto r = host_actions->listWorkspaces();
    if (!r) throw JsonRpcErrorException::internalError(r.error().message);
    return r.value();
  }
  if (method == "dsh/host/add_workspace") {
    requireAnyCap(ctx.capabilities, {"host_workspaces"}, "host_workspaces");
    const std::string kind = strParam(params, "kind", "local");
    const std::string mode_id = strParam(params, "targetModeId");
    const std::string grp_id = strParam(params, "targetGroupId");
    auto r = host_actions->addWorkspace(kind, mode_id, grp_id, stop);
    if (!r) return {{"cancelled", r.error().domain == ErrorDomain::Cancelled}, {"error", r.error().message}};
    return r.value();
  }
  if (method == "dsh/host/rename_workspace") {
    requireAnyCap(ctx.capabilities, {"host_workspaces"}, "host_workspaces");
    const std::string target = strParam(params, "workspaceKey", strParam(params, "workspaceId"));
    const std::string name = strParam(params, "name");
    if (target.empty() || name.empty()) {
      throw JsonRpcErrorException::invalidParams("workspaceKey/workspaceId and name are required");
    }
    auto r = host_actions->renameWorkspace(target, name);
    if (!r) throw JsonRpcErrorException::internalError(r.error().message);
    return {{"ok", true}};
  }
  if (method == "dsh/host/remove_workspace") {
    requireAnyCap(ctx.capabilities, {"host_workspaces"}, "host_workspaces");
    const std::string target = strParam(params, "workspaceKey", strParam(params, "workspaceId"));
    if (target.empty()) throw JsonRpcErrorException::invalidParams("workspaceKey or workspaceId is required");
    auto r = host_actions->removeWorkspace(target);
    if (!r) throw JsonRpcErrorException::internalError(r.error().message);
    return {{"ok", true}};
  }
  if (method == "dsh/host/reorder_workspace") {
    requireAnyCap(ctx.capabilities, {"host_workspaces"}, "host_workspaces");
    const std::string src = strParam(params, "srcKey");
    const std::string dst = strParam(params, "dstKey");
    const bool after = params.is_object() ? params.value("insertAfter", false) : false;
    if (src.empty() || dst.empty()) throw JsonRpcErrorException::invalidParams("srcKey and dstKey are required");
    auto r = host_actions->reorderWorkspace(src, dst, after);
    if (!r) throw JsonRpcErrorException::internalError(r.error().message);
    return {{"ok", true}};
  }
  if (method == "dsh/host/reveal_workspace") {
    requireAnyCap(ctx.capabilities, {"host_workspaces"}, "host_workspaces");
    const std::string path = strParam(params, "path");
    if (path.empty()) throw JsonRpcErrorException::invalidParams("path is required");
    auto r = host_actions->revealWorkspace(path);
    if (!r) throw JsonRpcErrorException::internalError(r.error().message);
    return {{"ok", true}};
  }
  if (method == "dsh/host/open_workspace_in_app") {
    requireAnyCap(ctx.capabilities, {"host_workspaces"}, "host_workspaces");
    const std::string app_id = strParam(params, "appId", "explorer");
    const std::string path = strParam(params, "path");
    if (path.empty()) throw JsonRpcErrorException::invalidParams("path is required");
    auto r = host_actions->openWorkspaceInApp(app_id, path);
    if (!r) throw JsonRpcErrorException::internalError(r.error().message);
    return {{"ok", true}};
  }

  throw JsonRpcErrorException::methodNotFound("Unsupported host method: " + std::string(method));
}

void HostApiDispatcher::dispatchNotification(const Context& ctx,
                                             std::string_view method,
                                             const nlohmann::json& params) {
  if (method == "notifications/dsh/toast") {
    if (auto host_actions = ctx.services ? ctx.services->get<ExternalPluginHostActions>() : nullptr) {
      const std::string msg = strParam(params, "message");
      const std::string tone = strParam(params, "tone", "info");
      const std::string act_lbl = strParam(params, "actionLabel");
      const std::string act_id = strParam(params, "actionId");
      nlohmann::json act_payload = (params.is_object() && params.contains("actionPayload"))
                                       ? params["actionPayload"]
                                       : nlohmann::json::object();
      if (!msg.empty()) {
        host_actions->showToast(msg, tone, act_lbl, act_id.empty() ? std::string_view{} : std::string_view(ctx.plugin_id),
                                act_id, act_payload);
      }
    }
    return;
  }

  if (method == "notifications/dsh/ui_event" && ctx.bus && params.is_object()) {
    const std::string topic = strParam(params, "topic");
    if (!topic.empty()) {
      ctx.bus->publish(PluginUiEventNotice{
          ctx.plugin_id, topic, params.contains("payload") ? params["payload"] : nlohmann::json::object()});
    }
    return;
  }

  if (method == "notifications/dsh/contribution_changed" && params.is_object()) {
    if (!hasCapability(ctx.capabilities, "ui_contributions")) return;
    if (auto store = ctx.services ? ctx.services->get<UiContributionStore>() : nullptr) {
      store->applyContributionPayload(ctx.plugin_id, params);
    }
    if (ctx.bus) {
      ctx.bus->publish(PluginContributionChangedEvent{ctx.plugin_id});
    }
  }
}

}  // namespace dsh::plugin
