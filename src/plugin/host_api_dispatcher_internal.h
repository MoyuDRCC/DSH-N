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


namespace dsh::plugin::host_api_dispatcher_detail {

using proto::rpc::JsonRpcErrorException;

inline std::mutex& kvMutex() {
  static std::mutex mu;
  return mu;
}

inline nlohmann::json readKvStoreLocked(const std::filesystem::path& file) {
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

inline void requireAnyCap(const std::unordered_set<std::string>& caps,
                   std::initializer_list<std::string_view> accepted,
                   std::string_view primary_label) {
  for (auto c : accepted) {
    if (HostApiDispatcher::hasCapability(caps, c)) return;
  }
  throw JsonRpcErrorException(-32003, "Missing capability: " + std::string(primary_label));
}

inline std::string strParam(const nlohmann::json& params, const char* k, std::string_view fallback = {}) {
  if (!params.is_object()) return std::string(fallback);
  auto it = params.find(k);
  return (it != params.end() && it->is_string()) ? it->get<std::string>() : std::string(fallback);
}

inline int intParam(const nlohmann::json& params, const char* k, int fallback = 0) {
  if (!params.is_object()) return fallback;
  auto it = params.find(k);
  if (it == params.end()) return fallback;
  if (it->is_number_integer()) return it->get<int>();
  if (it->is_number_unsigned()) return static_cast<int>(it->get<uint64_t>());
  return fallback;
}

// 严格整数参数：数值必须落在 int 范围且不能是浮点/字符串，越界由调用方报 invalidParams
inline bool strictIntParam(const nlohmann::json& params, const char* k, int& out) {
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

inline uint64_t uintParam(const nlohmann::json& params, const char* k, uint64_t fallback = 0) {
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

// ---- 动态槽位注册表（作用于 DSH-N 声明式原生槽位） ----
// 语义约定：
//   SlotCore.register / entriesOfSlot 的必填项、priority 冲突、排序与遮蔽规则；
//   SlotMap 键与 cardinality（下表的别名列）；
//   defineStore({ init, actions }) 的 Store seat 契约。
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
  std::string_view rc4_alias;  // 可接受的 SlotMap 键（空 = 无对应项，只接受 DSH-N 键）
  SlotGroup group;
  bool keyed;                  // true = keyed（cell = key）；false = list/single/hoc/chain（cell = id）
  bool session_scope;          // scope：session/session-maybe = true，root = false
  int card = 0;                // keyed==false 时的 cardinality：0=list、1=single、2=hoc、3=chain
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
    // 设置页插件分区（settings.section，list / root scope）
    {"settings.section", "", SlotGroup::SurfaceReact, false, false},
    // SlotMap 中其余 list / keyed 槽位（cordis-client-runner slot-catalog）：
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
    {"plugins.bundle.settings", "", SlotGroup::SurfaceReact, false, false},
    {"plugins.detail.actions", "", SlotGroup::SurfaceReact, false, false},
    {"plugins.detail.badge", "", SlotGroup::SurfaceReact, false, false},
    {"plugins.detail.section", "", SlotGroup::SurfaceReact, false, false},
    {"plugins.detail.toggle", "", SlotGroup::SurfaceReact, false, false, 1},
    {"plugins.item", "", SlotGroup::SurfaceReact, false, false},
    {"plugins.item.control", "", SlotGroup::SurfaceReact, true, false},
    {"plugins.item.preview", "", SlotGroup::SurfaceReact, true, false},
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
    // SlotMap 中的 single / hoc / chain 槽位（cordis-client-runner slot-catalog 其余 63 项）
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
    {"workspace.dialogs.directoryFlow", "", SlotGroup::SurfaceReact, false, false, 1},
    {"workspace.picker.directoryFlow", "", SlotGroup::SurfaceReact, false, false, 1},
};

inline const NativeSlotDef* findNativeSlot(std::string_view raw_name) {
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

inline SlotRegistry& slotRegistry() {
  static SlotRegistry registry;
  return registry;
}

// Store seat 状态覆盖在静态条目之上；身份字段在投影时再回写，状态不能篡改 cell 归属
inline nlohmann::json effectiveEntryItem(const SlotEntry& entry, const PluginSlotTable& table) {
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
inline void applyPendingSlotStores(std::vector<PendingSlotApply>& pending) {
  for (auto& p : pending) {
    if (auto store = p.services ? p.services->get<UiContributionStore>() : nullptr) {
      store->applyContributionPayload(p.plugin_id, p.payload);
    }
  }
}

// UI 通知在释放注册表锁之后发出（订阅者可能重入注册表）；订阅者只读 store 的最新快照。
inline void publishPendingSlotChanges(const std::vector<PendingSlotApply>& pending) {
  for (const auto& p : pending) {
    if (p.bus) p.bus->publish(PluginContributionChangedEvent{p.plugin_id});
  }
}

inline nlohmann::json slotGroupPayload(SlotGroup group, const std::vector<nlohmann::json>& items) {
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

// 按全局注册表语义重算一个组：条目来自所有插件（同 cell 同 priority 的冲突在注册时已全局拒绝），
// 先按 priority 升序（list 再按 order 升序）并以全局注册顺序 seq 兜底排序，每个 (槽位, cell) 取首个胜出者；
// cell 去重键含槽位名：composer.actions 与 message.actions 的同名 id 是两个独立 cell，不会互相吞掉。
// 胜出者只保留在其所属插件的载荷里；被跨插件遮蔽的条目不再投影，胜出者注销/停用后自动恢复。
// 受影响插件 = 本组有存活条目的插件 + 曾投影过本组但本次已无胜出者的插件（给它们投空载荷清旧家族）。
inline std::vector<PendingSlotApply> recomputeSlotGroupLocked(SlotRegistry& reg, SlotGroup group) {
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
inline void ensureSlotCleanupHooks(const HostApiDispatcher::Context& ctx) {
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

}  // namespace dsh::plugin::host_api_dispatcher_detail
