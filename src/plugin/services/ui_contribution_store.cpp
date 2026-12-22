#include "plugin/services/ui_contribution_store.h"

#include "base/time_utils.h"
#include "base/utf.h"
#include "compat/locks.h"
#include "compat/paths.h"

#include <algorithm>
#include <cctype>
#include <fstream>
#include <sstream>
#include <unordered_set>

namespace dsh::plugin {

namespace {

constexpr int64_t kOptimisticTtlMs = 3'000;

std::string strOr(const nlohmann::json& j, const char* k, std::string_view fallback = {}) {
  auto it = j.find(k);
  return (it != j.end() && it->is_string()) ? it->get<std::string>() : std::string(fallback);
}

int intOr(const nlohmann::json& j, const char* k, int fallback = 0) noexcept {
  auto it = j.find(k);
  return (it != j.end() && it->is_number_integer()) ? it->get<int>() : fallback;
}

bool boolOr(const nlohmann::json& j, const char* k, bool fallback = false) noexcept {
  auto it = j.find(k);
  return (it != j.end() && it->is_boolean()) ? it->get<bool>() : fallback;
}

uint64_t uint64Or(const nlohmann::json& j, const char* k, uint64_t fallback = 0) noexcept {
  auto it = j.find(k);
  if (it == j.end()) return fallback;
  if (it->is_number_unsigned()) return it->get<uint64_t>();
  if (it->is_number_integer()) {
    const int64_t v = it->get<int64_t>();
    return v >= 0 ? static_cast<uint64_t>(v) : fallback;
  }
  return fallback;
}

bool isValidHexColor(std::string_view s) noexcept {
  if (s.size() != 7 || s[0] != '#') return false;
  for (size_t i = 1; i < 7; ++i) {
    if (!std::isxdigit(static_cast<unsigned char>(s[i]))) return false;
  }
  return true;
}

std::vector<SidebarGroupModeSnapshot> parseSidebarModes(std::string_view plugin_id, const nlohmann::json& arr) {
  std::vector<SidebarGroupModeSnapshot> out;
  if (!arr.is_array()) return out;
  for (const auto& m : arr) {
    if (!m.is_object()) continue;
    SidebarGroupModeSnapshot snap;
    snap.plugin_id = std::string(plugin_id);
    snap.mode_id = strOr(m, "modeId", strOr(m, "id", "default"));
    if (snap.mode_id.empty()) continue;
    snap.full_mode_id = "plugin:" + snap.plugin_id + ":" + snap.mode_id;
    snap.label_zh = strOr(m, "labelZh", strOr(m, "label_zh", strOr(m, "label", snap.mode_id)));
    snap.label_en = strOr(m, "labelEn", strOr(m, "label_en", strOr(m, "label", snap.label_zh)));
    snap.icon = UiContributionStore::sanitizeIconField(strOr(m, "icon", "grid"));
    snap.manage_page_id = strOr(m, "managePageId", strOr(m, "pageId"));
    snap.supports_drill = boolOr(m, "supportsDrill", true);
    snap.supports_nested_tree = boolOr(m, "supportsNestedTree", true);
    snap.supports_create = boolOr(m, "supportsCreate", true);
    snap.supports_reorder = boolOr(m, "supportsReorder", true);
    snap.supports_assign = boolOr(m, "supportsAssign", true);
    snap.rev = uint64Or(m, "rev", 0);
    snap.acked_action_seq = uint64Or(m, "ackedActionSeq", 0);
    snap.priority = intOr(m, "priority", 0);
    snap.order = intOr(m, "order", 0);
    snap.seq = uint64Or(m, "seq", 0);

    if (m.contains("groups") && m["groups"].is_array()) {
      std::unordered_set<std::string> seen;
      for (const auto& g : m["groups"]) {
        if (!g.is_object()) continue;
        if (snap.groups.size() >= UiContributionStore::kMaxGroupsPerPlugin) break;
        SidebarGroupItem item;
        item.id = strOr(g, "id");
        item.label = strOr(g, "label", strOr(g, "name"));
        if (item.id.empty() || item.label.empty() || !seen.insert(item.id).second) continue;
        item.color = UiContributionStore::sanitizeColorHex(strOr(g, "color"));
        item.icon = UiContributionStore::sanitizeIconField(strOr(g, "icon"));
        item.pinned = boolOr(g, "pinned", false);
        item.deletable = boolOr(g, "deletable", true);
        item.renamable = boolOr(g, "renamable", true);
        item.draggable = boolOr(g, "draggable", true);
        item.badge = strOr(g, "badge");
        snap.groups.push_back(std::move(item));
      }
    }

    if (m.contains("assignments") && m["assignments"].is_object()) {
      for (auto it = m["assignments"].begin(); it != m["assignments"].end(); ++it) {
        if (snap.assignments.size() >= UiContributionStore::kMaxAssignmentsPerPlugin) break;
        if (!it.key().empty() && it.value().is_string() && !it.value().get_ref<const std::string&>().empty()) {
          snap.assignments[it.key()] = it.value().get<std::string>();
        }
      }
    }
    out.push_back(std::move(snap));
    if (out.size() >= 8) break;
  }
  return out;
}

nlohmann::json serializeSidebarMode(const SidebarGroupModeSnapshot& s) {
  nlohmann::json groups = nlohmann::json::array();
  for (const auto& g : s.groups) {
    groups.push_back({
        {"id", g.id},
        {"label", g.label},
        {"color", g.color},
        {"icon", g.icon},
        {"pinned", g.pinned},
        {"deletable", g.deletable},
        {"renamable", g.renamable},
        {"draggable", g.draggable},
        {"badge", g.badge},
    });
  }
  nlohmann::json assigns = nlohmann::json::object();
  for (const auto& [k, v] : s.assignments) assigns[k] = v;
  return {
      {"modeId", s.mode_id},
      {"labelZh", s.label_zh},
      {"labelEn", s.label_en},
      {"icon", s.icon},
      {"managePageId", s.manage_page_id},
      {"supportsDrill", s.supports_drill},
      {"supportsNestedTree", s.supports_nested_tree},
      {"supportsCreate", s.supports_create},
      {"supportsReorder", s.supports_reorder},
      {"supportsAssign", s.supports_assign},
      {"rev", s.rev},
      {"groups", std::move(groups)},
      {"assignments", std::move(assigns)},
  };
}

}  // namespace

std::string UiContributionStore::sanitizeIconField(std::string_view raw) {
  if (raw.empty()) return {};
  if (raw.starts_with("<svg") || raw.starts_with("<?xml")) {
    if (raw.size() > kMaxInlineSvgBytes) return {};
    return std::string(raw);
  }
  std::string out;
  out.reserve(std::min<size_t>(raw.size(), 32u));
  for (unsigned char c : raw) {
    if (out.size() >= 32) break;
    if (std::isalnum(c) || c == '-' || c == '_') {
      out.push_back(static_cast<char>(std::tolower(c)));
    }
  }
  return out;
}

std::string UiContributionStore::sanitizeColorHex(std::string_view raw) {
  return isValidHexColor(raw) ? std::string(raw) : std::string{};
}

void UiContributionStore::configureCacheDir(const std::filesystem::path& native_data_dir) {
  std::scoped_lock lk(mu_);
  cache_file_ = native_data_dir / "cache" / "sidebar-groups.json";
  loadColdCacheLocked();
  gen_.fetch_add(1, std::memory_order_release);
}

void UiContributionStore::recomputeHasWorkspaceMarksLocked() noexcept {
  bool any_marks = false;
  for (const auto& [_, c] : live_) {
    if (!c.workspace_marks.empty() || !c.registered_workspace_marks.empty()) {
      any_marks = true;
      break;
    }
  }
  has_workspace_marks_.store(any_marks, std::memory_order_release);
}

void UiContributionStore::loadColdCacheLocked() {
  cold_cache_.clear();
  if (cache_file_.empty()) return;
  std::ifstream in(compat::toNativeLongPath(cache_file_), std::ios::binary);
  if (!in.is_open()) return;
  std::ostringstream ss;
  ss << in.rdbuf();
  try {
    const std::string raw = ss.str();
    auto j = nlohmann::json::parse(utf::stripUtf8Bom(raw));
    if (!j.is_object() || !j.contains("plugins") || !j["plugins"].is_object()) return;
    for (auto it = j["plugins"].begin(); it != j["plugins"].end(); ++it) {
      auto modes = parseSidebarModes(it.key(), it.value());
      for (auto& m : modes) m.from_cold_cache = true;
      if (!modes.empty()) cold_cache_[it.key()] = std::move(modes);
    }
  } catch (...) {
  }
}

void UiContributionStore::persistColdCacheLocked() const {
  if (cache_file_.empty()) return;
  nlohmann::json plugins_obj = nlohmann::json::object();
  for (const auto& [pid, modes] : cold_cache_) {
    if (modes.empty()) continue;
    nlohmann::json arr = nlohmann::json::array();
    for (const auto& m : modes) arr.push_back(serializeSidebarMode(m));
    plugins_obj[pid] = std::move(arr);
  }
  for (const auto& [pid, pc] : live_) {
    // 旧 sidebarGroups 与动态 slots.register 注册的模式都要进冷缓存（都经 parseSidebarModes 回读）
    if (pc.sidebar_modes.empty() && pc.registered_sidebar_modes.empty()) continue;
    nlohmann::json arr = nlohmann::json::array();
    for (const auto& m : pc.sidebar_modes) arr.push_back(serializeSidebarMode(m));
    for (const auto& m : pc.registered_sidebar_modes) arr.push_back(serializeSidebarMode(m));
    plugins_obj[pid] = std::move(arr);
  }
  nlohmann::json doc = {{"version", 1}, {"plugins", std::move(plugins_obj)}};
  std::error_code ec;
  std::filesystem::create_directories(cache_file_.parent_path(), ec);
  (void)compat::writeFileAtomic(cache_file_, doc.dump(2) + "\n", false);
}

void UiContributionStore::applyContributionPayload(std::string_view plugin_id, const nlohmann::json& payload) {
  if (plugin_id.empty() || !payload.is_object()) return;
  const std::string pid(plugin_id);
  bool sidebar_updated = false;
  {
    std::scoped_lock lk(mu_);
    if (!live_.contains(pid)) plugin_order_.push_back(pid);
    auto& dst = live_[pid];

    // 1) 侧栏工作区分组快照（支持简写 sidebarGroups 单对象或数组）
    if (payload.contains("sidebarGroups")) {
      const auto& sg = payload["sidebarGroups"];
      nlohmann::json arr = sg.is_array() ? sg : (sg.is_object() ? nlohmann::json::array({sg}) : nlohmann::json::array());
      dst.sidebar_modes = parseSidebarModes(pid, arr);
      cold_cache_.erase(pid);
      // 收到包含确认序的权威快照后，立即释放对应的乐观投影覆盖层
      for (const auto& m : dst.sidebar_modes) {
        if (auto oit = optimistic_.find(m.full_mode_id);
            oit != optimistic_.end() && m.acked_action_seq >= oit->second.pending_seq) {
          optimistic_.erase(oit);
        }
      }
      sidebar_updated = true;
    }

    // 2) 动态菜单贡献项
    if (payload.contains("menus") && payload["menus"].is_array()) {
      dst.dynamic_menus.clear();
      for (const auto& mi : payload["menus"]) {
        if (!mi.is_object()) continue;
        if (dst.dynamic_menus.size() >= kMaxMenusPerPlugin) break;
        ContributedMenuItem item;
        item.plugin_id = pid;
        item.menu_id = strOr(mi, "menuId", strOr(mi, "id"));
        item.slot = strOr(mi, "slot");
        if (item.menu_id.empty() || item.slot.empty()) continue;
        item.label_zh = strOr(mi, "labelZh", strOr(mi, "label_zh", strOr(mi, "label", item.menu_id)));
        item.label_en = strOr(mi, "labelEn", strOr(mi, "label_en", strOr(mi, "label", item.label_zh)));
        item.icon = sanitizeIconField(strOr(mi, "icon"));
        item.when = strOr(mi, "when");
        item.action_id = strOr(mi, "actionId", strOr(mi, "action_id", item.menu_id));
        item.order = intOr(mi, "order", 100);
        item.divided = boolOr(mi, "divided", false);
        item.danger = boolOr(mi, "danger", false);
        item.checked = boolOr(mi, "checked", false);
        item.disabled = boolOr(mi, "disabled", false);
        dst.dynamic_menus.push_back(std::move(item));
      }
    }

    // 3) 会话主区顶栏标签条
    if (payload.contains("headerBar")) {
      const auto& hb = payload["headerBar"];
      if (hb.is_null() || (hb.is_object() && boolOr(hb, "clear", false))) {
        dst.header_bar.reset();
      } else if (hb.is_object()) {
        HeaderBarSnapshot snap;
        snap.plugin_id = pid;
        snap.priority = intOr(hb, "priority", 100);
        if (hb.contains("items") && hb["items"].is_array()) {
          for (const auto& it : hb["items"]) {
            if (!it.is_object()) continue;
            if (snap.items.size() >= kMaxHeaderItemsPerPlugin) break;
            HeaderBarItem hi;
            hi.id = strOr(it, "id");
            hi.title = strOr(it, "title", strOr(it, "label"));
            if (hi.id.empty()) continue;
            hi.icon = sanitizeIconField(strOr(it, "icon"));
            hi.status = strOr(it, "status");
            hi.dot_color = sanitizeColorHex(strOr(it, "dotColor"));
            hi.badge = strOr(it, "badge");
            hi.tooltip = strOr(it, "tooltip");
            hi.running = boolOr(it, "running", false) || hi.status == "running";
            hi.active = boolOr(it, "active", false);
            hi.closable = boolOr(it, "closable", true);
            snap.items.push_back(std::move(hi));
          }
        }
        if (hb.contains("trailingActions") && hb["trailingActions"].is_array()) {
          for (const auto& act : hb["trailingActions"]) {
            if (!act.is_object() || snap.trailing_actions.size() >= 8) continue;
            HeaderBarAction a;
            a.id = strOr(act, "id");
            if (a.id.empty()) continue;
            a.label = strOr(act, "label");
            a.icon = sanitizeIconField(strOr(act, "icon"));
            a.tooltip = strOr(act, "tooltip", a.label);
            snap.trailing_actions.push_back(std::move(a));
          }
        }
        dst.header_bar = std::move(snap);
      }
    }

    // 4) 聊天区右上角悬浮状态卡
    if (payload.contains("cornerOverlays") || payload.contains("cornerOverlay")) {
      const auto& raw = payload.contains("cornerOverlays") ? payload["cornerOverlays"] : payload["cornerOverlay"];
      dst.corner_overlays.clear();
      nlohmann::json arr = raw.is_array() ? raw : (raw.is_object() ? nlohmann::json::array({raw}) : nlohmann::json::array());
      for (const auto& ov : arr) {
        if (!ov.is_object() || dst.corner_overlays.size() >= 4) continue;
        CornerOverlaySnapshot snap;
        snap.plugin_id = pid;
        snap.overlay_id = strOr(ov, "id", "default");
        snap.title = strOr(ov, "title");
        if (snap.title.empty()) continue;
        snap.summary = strOr(ov, "summary");
        snap.badge = strOr(ov, "badge");
        snap.icon = sanitizeIconField(strOr(ov, "icon"));
        snap.collapsed = boolOr(ov, "collapsed", false);
        if (ov.contains("items") && ov["items"].is_array()) {
          for (const auto& it : ov["items"]) {
            if (!it.is_object() || snap.items.size() >= kMaxOverlayItemsPerPlugin) break;
            CornerOverlayListItem li;
            li.id = strOr(it, "id");
            li.text = strOr(it, "text", strOr(it, "title"));
            li.status = strOr(it, "status", "pending");
            li.detail = strOr(it, "detail");
            if (!li.text.empty()) snap.items.push_back(std::move(li));
          }
        }
        if (ov.contains("actions") && ov["actions"].is_array()) {
          for (const auto& act : ov["actions"]) {
            if (!act.is_object() || snap.actions.size() >= 6) continue;
            HeaderBarAction a;
            a.id = strOr(act, "id");
            if (a.id.empty()) continue;
            a.label = strOr(act, "label");
            a.icon = sanitizeIconField(strOr(act, "icon"));
            a.tooltip = strOr(act, "tooltip", a.label);
            snap.actions.push_back(std::move(a));
          }
        }
        dst.corner_overlays.push_back(std::move(snap));
      }
    }

    // 5) 会话行微标映射
    if (payload.contains("sessionBadges") && payload["sessionBadges"].is_object()) {
      dst.session_badges.clear();
      size_t count = 0;
      for (auto it = payload["sessionBadges"].begin(); it != payload["sessionBadges"].end(); ++it) {
        if (++count > kMaxAssignmentsPerPlugin) break;
        if (it.key().empty()) continue;
        nlohmann::json arr = it.value().is_array()
                                 ? it.value()
                                 : (it.value().is_object() ? nlohmann::json::array({it.value()}) : nlohmann::json::array());
        auto& vec = dst.session_badges[it.key()];
        for (const auto& b : arr) {
          if (!b.is_object() || vec.size() >= 2) break;
          SessionBadgeItem bi;
          bi.plugin_id = pid;
          bi.session_id = it.key();
          bi.icon = sanitizeIconField(strOr(b, "icon"));
          bi.color = sanitizeColorHex(strOr(b, "color"));
          bi.tooltip = strOr(b, "tooltip");
          if (!bi.icon.empty() || !bi.color.empty()) vec.push_back(std::move(bi));
        }
      }
    }

    // 6) 动态输入框 / 消息动作按钮
    if (payload.contains("actions") && payload["actions"].is_array()) {
      dst.dynamic_actions.clear();
      for (const auto& act : payload["actions"]) {
        if (!act.is_object() || dst.dynamic_actions.size() >= 24) break;
        DynamicActionItem item;
        item.plugin_id = pid;
        item.id = strOr(act, "id");
        item.slot = strOr(act, "slot", "composer");
        if (item.id.empty()) continue;
        item.label_zh = strOr(act, "labelZh", strOr(act, "label_zh", strOr(act, "label", item.id)));
        item.label_en = strOr(act, "labelEn", strOr(act, "label_en", strOr(act, "label", item.label_zh)));
        item.icon = sanitizeIconField(strOr(act, "icon"));
        item.badge = strOr(act, "badge");
        item.action_id = strOr(act, "actionId", strOr(act, "action_id", item.id));
        item.prompt_template = strOr(act, "promptTemplate", strOr(act, "prompt_template"));
        item.dock_tab_kind = strOr(act, "dockTabKind", strOr(act, "dock_tab_kind"));
        item.active = boolOr(act, "active", false);
        item.disabled = boolOr(act, "disabled", false);
        dst.dynamic_actions.push_back(std::move(item));
      }
    }

    // 7) 会话面板活动行尾控制动作（conversation.session.panel.activity.item.actions）
    if (payload.contains("sessionPanelActivityActions") && payload["sessionPanelActivityActions"].is_array()) {
      dst.session_panel_activity_actions.clear();
      for (const auto& act : payload["sessionPanelActivityActions"]) {
        if (!act.is_object() || dst.session_panel_activity_actions.size() >= 32) break;
        SessionPanelActivityActionItem item;
        item.plugin_id = pid;
        item.activity_id = strOr(act, "activityId", strOr(act, "activity_id"));
        item.id = strOr(act, "id");
        if (item.activity_id.empty() || item.id.empty()) continue;
        item.label_zh = strOr(act, "labelZh", strOr(act, "label_zh", strOr(act, "label", item.id)));
        item.label_en = strOr(act, "labelEn", strOr(act, "label_en", strOr(act, "label", item.label_zh)));
        item.icon = sanitizeIconField(strOr(act, "icon"));
        item.tooltip_zh = strOr(act, "tooltipZh", strOr(act, "tooltip_zh", strOr(act, "tooltip", item.label_zh)));
        item.tooltip_en = strOr(act, "tooltipEn", strOr(act, "tooltip_en", strOr(act, "tooltip", item.label_en)));
        item.action_id = strOr(act, "actionId", strOr(act, "action_id", item.id));
        item.order = intOr(act, "order", 100);
        item.disabled = boolOr(act, "disabled", false);
        dst.session_panel_activity_actions.push_back(std::move(item));
      }
    }

    // 8) 工作区区头动作（sidebar.workspaces.header.action，每插件最多 8 个；传 null 清空）
    if (payload.contains("workspaceHeaderActions")) {
      dst.workspace_header_actions.clear();
      if (payload["workspaceHeaderActions"].is_array()) {
        for (const auto& act : payload["workspaceHeaderActions"]) {
          if (!act.is_object() || dst.workspace_header_actions.size() >= 8) break;
          WorkspaceHeaderActionItem item;
          item.plugin_id = pid;
          item.id = strOr(act, "id");
          if (item.id.empty()) continue;
          item.label_zh = strOr(act, "labelZh", strOr(act, "label_zh", strOr(act, "label", item.id)));
          item.label_en = strOr(act, "labelEn", strOr(act, "label_en", strOr(act, "label", item.label_zh)));
          item.icon = sanitizeIconField(strOr(act, "icon", "puzzle"));
          item.tooltip_zh = strOr(act, "tooltipZh", strOr(act, "tooltip_zh", strOr(act, "tooltip", item.label_zh)));
          item.tooltip_en = strOr(act, "tooltipEn", strOr(act, "tooltip_en", strOr(act, "tooltip", item.label_en)));
          item.action_id = strOr(act, "actionId", strOr(act, "action_id", item.id));
          item.order = intOr(act, "order", 100);
          item.disabled = boolOr(act, "disabled", false);
          dst.workspace_header_actions.push_back(std::move(item));
        }
      }
    }

    // 8b) 动态槽位注册表（dsh.slots.register）投影：与上面的旧快照字段分开存放，两套 API 互不清空。
    //      条目带全局排序键 priority/order/seq，getter 据此跨插件全局排序（旧快照项不在这些字段里）。
    if (payload.contains("registeredActions") && payload["registeredActions"].is_array()) {
      dst.registered_dynamic_actions.clear();
      for (const auto& act : payload["registeredActions"]) {
        if (!act.is_object() || dst.registered_dynamic_actions.size() >= 24) break;
        DynamicActionItem item;
        item.plugin_id = pid;
        item.id = strOr(act, "id");
        item.slot = strOr(act, "slot", "composer");
        if (item.id.empty()) continue;
        item.label_zh = strOr(act, "labelZh", strOr(act, "label_zh", strOr(act, "label", item.id)));
        item.label_en = strOr(act, "labelEn", strOr(act, "label_en", strOr(act, "label", item.label_zh)));
        item.icon = sanitizeIconField(strOr(act, "icon"));
        item.badge = strOr(act, "badge");
        item.action_id = strOr(act, "actionId", strOr(act, "action_id", item.id));
        item.prompt_template = strOr(act, "promptTemplate", strOr(act, "prompt_template"));
        item.dock_tab_kind = strOr(act, "dockTabKind", strOr(act, "dock_tab_kind"));
        item.active = boolOr(act, "active", false);
        item.disabled = boolOr(act, "disabled", false);
        item.priority = intOr(act, "priority", 0);
        item.order = intOr(act, "order", 0);
        item.seq = uint64Or(act, "seq", 0);
        dst.registered_dynamic_actions.push_back(std::move(item));
      }
    }
    if (payload.contains("registeredActivityActions") && payload["registeredActivityActions"].is_array()) {
      dst.registered_activity_actions.clear();
      for (const auto& act : payload["registeredActivityActions"]) {
        if (!act.is_object() || dst.registered_activity_actions.size() >= 32) break;
        SessionPanelActivityActionItem item;
        item.plugin_id = pid;
        item.activity_id = strOr(act, "activityId", strOr(act, "activity_id"));
        item.id = strOr(act, "id");
        if (item.activity_id.empty() || item.id.empty()) continue;
        item.label_zh = strOr(act, "labelZh", strOr(act, "label_zh", strOr(act, "label", item.id)));
        item.label_en = strOr(act, "labelEn", strOr(act, "label_en", strOr(act, "label", item.label_zh)));
        item.icon = sanitizeIconField(strOr(act, "icon"));
        item.tooltip_zh = strOr(act, "tooltipZh", strOr(act, "tooltip_zh", strOr(act, "tooltip", item.label_zh)));
        item.tooltip_en = strOr(act, "tooltipEn", strOr(act, "tooltip_en", strOr(act, "tooltip", item.label_en)));
        item.action_id = strOr(act, "actionId", strOr(act, "action_id", item.id));
        item.order = intOr(act, "order", 100);
        item.disabled = boolOr(act, "disabled", false);
        item.priority = intOr(act, "priority", 0);
        item.seq = uint64Or(act, "seq", 0);
        dst.registered_activity_actions.push_back(std::move(item));
      }
    }
    if (payload.contains("registeredWorkspaceHeaderActions") &&
        payload["registeredWorkspaceHeaderActions"].is_array()) {
      dst.registered_header_actions.clear();
      for (const auto& act : payload["registeredWorkspaceHeaderActions"]) {
        if (!act.is_object() || dst.registered_header_actions.size() >= 8) break;
        WorkspaceHeaderActionItem item;
        item.plugin_id = pid;
        item.id = strOr(act, "id");
        if (item.id.empty()) continue;
        item.label_zh = strOr(act, "labelZh", strOr(act, "label_zh", strOr(act, "label", item.id)));
        item.label_en = strOr(act, "labelEn", strOr(act, "label_en", strOr(act, "label", item.label_zh)));
        item.icon = sanitizeIconField(strOr(act, "icon", "puzzle"));
        item.tooltip_zh = strOr(act, "tooltipZh", strOr(act, "tooltip_zh", strOr(act, "tooltip", item.label_zh)));
        item.tooltip_en = strOr(act, "tooltipEn", strOr(act, "tooltip_en", strOr(act, "tooltip", item.label_en)));
        item.action_id = strOr(act, "actionId", strOr(act, "action_id", item.id));
        item.order = intOr(act, "order", 100);
        item.disabled = boolOr(act, "disabled", false);
        item.priority = intOr(act, "priority", 0);
        item.seq = uint64Or(act, "seq", 0);
        dst.registered_header_actions.push_back(std::move(item));
      }
    }
    if (payload.contains("registeredCornerOverlays") && payload["registeredCornerOverlays"].is_array()) {
      dst.registered_corner_overlays.clear();
      for (const auto& ov : payload["registeredCornerOverlays"]) {
        if (!ov.is_object() || dst.registered_corner_overlays.size() >= 4) continue;
        CornerOverlaySnapshot snap;
        snap.plugin_id = pid;
        snap.overlay_id = strOr(ov, "id", "default");
        snap.title = strOr(ov, "title");
        if (snap.title.empty()) continue;
        snap.summary = strOr(ov, "summary");
        snap.badge = strOr(ov, "badge");
        snap.icon = sanitizeIconField(strOr(ov, "icon"));
        snap.collapsed = boolOr(ov, "collapsed", false);
        if (ov.contains("items") && ov["items"].is_array()) {
          for (const auto& it : ov["items"]) {
            if (!it.is_object() || snap.items.size() >= kMaxOverlayItemsPerPlugin) break;
            CornerOverlayListItem li;
            li.id = strOr(it, "id");
            li.text = strOr(it, "text", strOr(it, "title"));
            li.status = strOr(it, "status", "pending");
            li.detail = strOr(it, "detail");
            if (!li.text.empty()) snap.items.push_back(std::move(li));
          }
        }
        if (ov.contains("actions") && ov["actions"].is_array()) {
          for (const auto& act : ov["actions"]) {
            if (!act.is_object() || snap.actions.size() >= 6) continue;
            HeaderBarAction a;
            a.id = strOr(act, "id");
            if (a.id.empty()) continue;
            a.label = strOr(act, "label");
            a.icon = sanitizeIconField(strOr(act, "icon"));
            a.tooltip = strOr(act, "tooltip", a.label);
            snap.actions.push_back(std::move(a));
          }
        }
        snap.priority = intOr(ov, "priority", 0);
        snap.order = intOr(ov, "order", 0);
        snap.seq = uint64Or(ov, "seq", 0);
        dst.registered_corner_overlays.push_back(std::move(snap));
      }
    }

    // 8c) 顶栏标签条（chat.header_bar）动态注册：每个插件聚合成一条 HeaderBarSnapshot，条目按全局键排序
    if (payload.contains("registeredHeaderBarItems") && payload["registeredHeaderBarItems"].is_array()) {
      dst.registered_header_bar.reset();
      HeaderBarSnapshot snap;
      snap.plugin_id = pid;
      for (const auto& it : payload["registeredHeaderBarItems"]) {
        if (!it.is_object()) continue;
        if (snap.items.size() >= kMaxHeaderItemsPerPlugin) break;
        HeaderBarItem hi;
        hi.id = strOr(it, "id");
        if (hi.id.empty()) continue;
        hi.title = strOr(it, "title", strOr(it, "label", hi.id));
        hi.icon = sanitizeIconField(strOr(it, "icon"));
        hi.status = strOr(it, "status");
        hi.dot_color = sanitizeColorHex(strOr(it, "dotColor"));
        hi.badge = strOr(it, "badge");
        hi.tooltip = strOr(it, "tooltip");
        hi.running = boolOr(it, "running", false) || hi.status == "running";
        hi.active = boolOr(it, "active", false);
        hi.closable = boolOr(it, "closable", true);
        hi.priority = intOr(it, "priority", 0);
        hi.order = intOr(it, "order", 0);
        hi.seq = uint64Or(it, "seq", 0);
        snap.items.push_back(std::move(hi));
      }
      if (!snap.items.empty()) {
        std::stable_sort(snap.items.begin(), snap.items.end(),
                         [](const HeaderBarItem& a, const HeaderBarItem& b) {
                           if (a.priority != b.priority) return a.priority < b.priority;
                           if (a.order != b.order) return a.order < b.order;
                           return a.seq < b.seq;
                         });
        snap.priority = snap.items.front().priority;
        snap.order = snap.items.front().order;
        snap.seq = snap.items.front().seq;
        dst.registered_header_bar = std::move(snap);
      }
    }

    // 8d) 会话行微标（sidebar.session.badges）动态注册：每条条目自带 sessionId，跨插件按全局键合并
    if (payload.contains("registeredSessionBadges") && payload["registeredSessionBadges"].is_array()) {
      dst.registered_session_badges.clear();
      for (const auto& act : payload["registeredSessionBadges"]) {
        if (!act.is_object() || dst.registered_session_badges.size() >= 64) break;
        SessionBadgeItem bi;
        bi.plugin_id = pid;
        // sessionId/session_id 优先；缺失或为空时兼容用槽位 cell id 作为会话 ID（registerSlot 会回填 id）
        bi.session_id = strOr(act, "sessionId");
        if (bi.session_id.empty()) bi.session_id = strOr(act, "session_id");
        if (bi.session_id.empty()) bi.session_id = strOr(act, "id");
        if (bi.session_id.empty()) continue;
        bi.icon = sanitizeIconField(strOr(act, "icon"));
        bi.color = sanitizeColorHex(strOr(act, "color"));
        bi.tooltip = strOr(act, "tooltip");
        if (bi.icon.empty() && bi.color.empty()) continue;
        bi.priority = intOr(act, "priority", 0);
        bi.order = intOr(act, "order", 0);
        bi.seq = uint64Or(act, "seq", 0);
        dst.registered_session_badges.push_back(std::move(bi));
      }
    }

    // 8e) 工作区标记（workspace.mark）动态注册：按 workspaceId/pathKey 归组
    if (payload.contains("registeredWorkspaceMarks") && payload["registeredWorkspaceMarks"].is_array()) {
      dst.registered_workspace_marks.clear();
      for (const auto& m : payload["registeredWorkspaceMarks"]) {
        if (!m.is_object()) continue;
        // workspaceId/pathKey/key 优先；缺失或为空时兼容用槽位 cell id 作为工作区键（registerSlot 会回填 id）
        std::string key = strOr(m, "workspaceId");
        if (key.empty()) key = strOr(m, "pathKey");
        if (key.empty()) key = strOr(m, "key");
        if (key.empty()) key = strOr(m, "id");
        if (key.empty()) continue;
        auto& marks = dst.registered_workspace_marks[key];
        if (marks.size() >= 3) continue;
        WorkspaceMarkItem item;
        item.plugin_id = pid;
        item.icon = sanitizeIconField(strOr(m, "icon"));
        item.badge = strOr(m, "badge", strOr(m, "label"));
        if (item.icon.empty() && item.badge.empty()) continue;
        item.color = sanitizeColorHex(strOr(m, "color"));
        item.tooltip_zh = strOr(m, "tooltipZh", strOr(m, "tooltip_zh", strOr(m, "tooltip")));
        item.tooltip_en = strOr(m, "tooltipEn", strOr(m, "tooltip_en", strOr(m, "tooltip", item.tooltip_zh)));
        item.priority = intOr(m, "priority", 0);
        item.order = intOr(m, "order", 0);
        item.seq = uint64Or(m, "seq", 0);
        marks.push_back(std::move(item));
      }
      recomputeHasWorkspaceMarksLocked();
    }

    // 8f) 侧栏工作区分组模式（sidebar.workspace_groups）动态注册
    if (payload.contains("registeredSidebarGroups") && payload["registeredSidebarGroups"].is_array()) {
      dst.registered_sidebar_modes = parseSidebarModes(pid, payload["registeredSidebarGroups"]);
    }

    // 9) 工作区标记（workspace.mark，按 workspaceId 或 pathKey 索引；传 null 清空）
    if (payload.contains("workspaceMarks")) {
      dst.workspace_marks.clear();
      if (payload["workspaceMarks"].is_object()) {
        for (auto it = payload["workspaceMarks"].begin(); it != payload["workspaceMarks"].end(); ++it) {
          if (dst.workspace_marks.size() >= kMaxAssignmentsPerPlugin) break;
          if (it.key().empty()) continue;
          nlohmann::json arr = it.value().is_array()
                                   ? it.value()
                                   : (it.value().is_object() ? nlohmann::json::array({it.value()})
                                                             : nlohmann::json::array());
          std::vector<WorkspaceMarkItem> marks;
          for (const auto& m : arr) {
            if (!m.is_object() || marks.size() >= 3) break;
            WorkspaceMarkItem item;
            item.plugin_id = pid;
            item.icon = sanitizeIconField(strOr(m, "icon"));
            item.badge = strOr(m, "badge", strOr(m, "label"));
            if (item.icon.empty() && item.badge.empty()) continue;
            item.color = sanitizeColorHex(strOr(m, "color"));
            item.tooltip_zh = strOr(m, "tooltipZh", strOr(m, "tooltip_zh", strOr(m, "tooltip")));
            item.tooltip_en = strOr(m, "tooltipEn", strOr(m, "tooltip_en", strOr(m, "tooltip", item.tooltip_zh)));
            marks.push_back(std::move(item));
          }
          if (!marks.empty()) dst.workspace_marks[it.key()] = std::move(marks);
        }
      }
      recomputeHasWorkspaceMarksLocked();
    }

    if (sidebar_updated) persistColdCacheLocked();
  }
  gen_.fetch_add(1, std::memory_order_release);
}

void UiContributionStore::setManifestMenus(std::string_view plugin_id, const std::vector<ContributedMenuItem>& items) {
  if (plugin_id.empty()) return;
  const std::string pid(plugin_id);
  {
    std::scoped_lock lk(mu_);
    if (!live_.contains(pid)) plugin_order_.push_back(pid);
    auto& dst = live_[pid].manifest_menus;
    dst.clear();
    for (const auto& it : items) {
      if (dst.size() >= kMaxMenusPerPlugin) break;
      ContributedMenuItem copy = it;
      copy.plugin_id = pid;
      copy.from_manifest = true;
      dst.push_back(std::move(copy));
    }
  }
  gen_.fetch_add(1, std::memory_order_release);
}

void UiContributionStore::removePlugin(std::string_view plugin_id) {
  const std::string pid(plugin_id);
  {
    std::scoped_lock lk(mu_);
    live_.erase(pid);
    cold_cache_.erase(pid);
    plugin_order_.erase(std::remove(plugin_order_.begin(), plugin_order_.end(), pid), plugin_order_.end());
    recomputeHasWorkspaceMarksLocked();
    const std::string prefix = "plugin:" + pid + ":";
    for (auto it = optimistic_.begin(); it != optimistic_.end();) {
      if (it->first.starts_with(prefix)) it = optimistic_.erase(it);
      else ++it;
    }
  }
  gen_.fetch_add(1, std::memory_order_release);
}

void UiContributionStore::clearColdCacheForPlugin(std::string_view plugin_id) {
  std::scoped_lock lk(mu_);
  if (cold_cache_.erase(std::string(plugin_id)) > 0) {
    gen_.fetch_add(1, std::memory_order_release);
  }
}

void UiContributionStore::applyOptimisticAssign(std::string_view full_mode_id,
                                                const std::vector<std::string>& target_keys,
                                                std::string_view group_id,
                                                uint64_t action_seq) {
  if (full_mode_id.empty() || target_keys.empty()) return;
  {
    std::scoped_lock lk(mu_);
    auto& ov = optimistic_[std::string(full_mode_id)];
    ov.pending_seq = std::max(ov.pending_seq, action_seq);
    ov.created_ms = nowEpochMs();
    for (const auto& k : target_keys) {
      if (!k.empty()) ov.assign_overrides[k] = std::string(group_id);
    }
  }
  gen_.fetch_add(1, std::memory_order_release);
}

void UiContributionStore::applyOptimisticReorder(std::string_view full_mode_id,
                                                 const std::vector<std::string>& ordered_group_ids,
                                                 uint64_t action_seq) {
  if (full_mode_id.empty() || ordered_group_ids.empty()) return;
  {
    std::scoped_lock lk(mu_);
    auto& ov = optimistic_[std::string(full_mode_id)];
    ov.pending_seq = std::max(ov.pending_seq, action_seq);
    ov.created_ms = nowEpochMs();
    ov.has_reorder = true;
    ov.ordered_ids = ordered_group_ids;
  }
  gen_.fetch_add(1, std::memory_order_release);
}

void UiContributionStore::clearOptimistic(std::string_view full_mode_id) {
  std::scoped_lock lk(mu_);
  if (optimistic_.erase(std::string(full_mode_id)) > 0) {
    gen_.fetch_add(1, std::memory_order_release);
  }
}

SidebarGroupModeSnapshot UiContributionStore::applyOptimisticOverlay(SidebarGroupModeSnapshot base,
                                                                     const OptimisticOverlay& ov) {
  for (const auto& [k, gid] : ov.assign_overrides) {
    if (gid.empty()) base.assignments.erase(k);
    else base.assignments[k] = gid;
  }
  if (ov.has_reorder && !ov.ordered_ids.empty()) {
    std::unordered_map<std::string, size_t> rank;
    for (size_t i = 0; i < ov.ordered_ids.size(); ++i) rank[ov.ordered_ids[i]] = i;
    std::stable_sort(base.groups.begin(), base.groups.end(), [&](const SidebarGroupItem& a, const SidebarGroupItem& b) {
      const size_t ra = rank.contains(a.id) ? rank.at(a.id) : ov.ordered_ids.size();
      const size_t rb = rank.contains(b.id) ? rank.at(b.id) : ov.ordered_ids.size();
      return ra < rb;
    });
  }
  return base;
}

std::vector<SidebarGroupModeSnapshot> UiContributionStore::listSidebarGroupModes() const {
  std::vector<SidebarGroupModeSnapshot> out;
  const int64_t now_ms = nowEpochMs();
  std::scoped_lock lk(mu_);
  std::unordered_set<std::string> seen_modes;

  auto appendMode = [&](SidebarGroupModeSnapshot snap) {
    if (!seen_modes.insert(snap.full_mode_id).second) return;
    if (auto oit = optimistic_.find(snap.full_mode_id);
        oit != optimistic_.end() && (now_ms - oit->second.created_ms) <= kOptimisticTtlMs &&
        snap.acked_action_seq < oit->second.pending_seq) {
      snap = applyOptimisticOverlay(std::move(snap), oit->second);
    }
    out.push_back(std::move(snap));
  };

  for (const auto& pid : plugin_order_) {
    auto it = live_.find(pid);
    if (it == live_.end()) continue;
    for (const auto& m : it->second.sidebar_modes) appendMode(m);
  }
  // 动态注册投影的侧栏模式：跨插件按 (priority, order, seq) 排序后追加；同 full_mode_id 仍以先前快照为准。
  // 限制：旧 sidebarGroups 快照始终排在动态注册模式之前，两者之间不做 priority 交错排序。
  std::vector<SidebarGroupModeSnapshot> registered;
  for (const auto& pid : plugin_order_) {
    auto it = live_.find(pid);
    if (it == live_.end()) continue;
    for (const auto& m : it->second.registered_sidebar_modes) registered.push_back(m);
  }
  std::stable_sort(registered.begin(), registered.end(),
                   [](const SidebarGroupModeSnapshot& a, const SidebarGroupModeSnapshot& b) {
                     if (a.priority != b.priority) return a.priority < b.priority;
                     if (a.order != b.order) return a.order < b.order;
                     return a.seq < b.seq;
                   });
  for (auto& m : registered) appendMode(std::move(m));
  for (const auto& [pid, modes] : cold_cache_) {
    const auto lit = live_.find(pid);
    if (lit != live_.end() &&
        (!lit->second.sidebar_modes.empty() || !lit->second.registered_sidebar_modes.empty())) {
      continue;
    }
    for (const auto& m : modes) appendMode(m);
  }
  return out;
}

std::optional<SidebarGroupModeSnapshot> UiContributionStore::findSidebarGroupMode(std::string_view full_mode_id) const {
  const auto all = listSidebarGroupModes();
  for (const auto& m : all) {
    if (m.full_mode_id == full_mode_id) return m;
  }
  return std::nullopt;
}

std::vector<ContributedMenuItem> UiContributionStore::listMenus(std::string_view slot) const {
  std::vector<ContributedMenuItem> out;
  std::scoped_lock lk(mu_);
  for (const auto& pid : plugin_order_) {
    auto it = live_.find(pid);
    if (it == live_.end()) continue;
    std::unordered_set<std::string> overridden;
    for (const auto& dm : it->second.dynamic_menus) {
      if (dm.slot == slot) {
        overridden.insert(dm.menu_id);
        out.push_back(dm);
      }
    }
    for (const auto& mm : it->second.manifest_menus) {
      if (mm.slot == slot && !overridden.contains(mm.menu_id)) out.push_back(mm);
    }
  }
  std::stable_sort(out.begin(), out.end(),
                   [](const ContributedMenuItem& a, const ContributedMenuItem& b) { return a.order < b.order; });
  return out;
}

std::vector<HeaderBarSnapshot> UiContributionStore::listHeaderBars() const {
  std::vector<HeaderBarSnapshot> out;
  std::scoped_lock lk(mu_);
  for (const auto& pid : plugin_order_) {
    auto it = live_.find(pid);
    if (it != live_.end() && it->second.header_bar.has_value() && !it->second.header_bar->items.empty()) {
      out.push_back(*it->second.header_bar);
    }
    if (it != live_.end() && it->second.registered_header_bar.has_value() &&
        !it->second.registered_header_bar->items.empty()) {
      out.push_back(*it->second.registered_header_bar);
    }
  }
  // 动态注册项带全局排序键；旧快照项默认 order=seq=0、priority 不变，因此保持原有相对顺序。
  // 限制：同一插件的注册项聚合为一条 HeaderBarSnapshot；跨插件不会把条目交错进同一条顶栏，只按快照键排序。
  std::stable_sort(out.begin(), out.end(), [](const HeaderBarSnapshot& a, const HeaderBarSnapshot& b) {
    if (a.priority != b.priority) return a.priority < b.priority;
    if (a.order != b.order) return a.order < b.order;
    return a.seq < b.seq;
  });
  return out;
}

std::vector<CornerOverlaySnapshot> UiContributionStore::listCornerOverlays() const {
  std::vector<CornerOverlaySnapshot> out;
  std::scoped_lock lk(mu_);
  for (const auto& pid : plugin_order_) {
    auto it = live_.find(pid);
    if (it == live_.end()) continue;
    for (const auto& ov : it->second.corner_overlays) out.push_back(ov);
  }
  // 注册表投影跨插件按全局 (priority, order, seq) 排序：不再按 plugin_order 把插件块拼在一起
  std::vector<CornerOverlaySnapshot> registered;
  for (const auto& pid : plugin_order_) {
    auto it = live_.find(pid);
    if (it == live_.end()) continue;
    for (const auto& ov : it->second.registered_corner_overlays) registered.push_back(ov);
  }
  std::stable_sort(registered.begin(), registered.end(),
                   [](const CornerOverlaySnapshot& a, const CornerOverlaySnapshot& b) {
                     if (a.priority != b.priority) return a.priority < b.priority;
                     if (a.order != b.order) return a.order < b.order;
                     return a.seq < b.seq;
                   });
  out.insert(out.end(), registered.begin(), registered.end());
  // 旧快照项 priority/order 为 0，稳定排序后仍保持原有顺序，并排在等键注册项之前
  std::stable_sort(out.begin(), out.end(), [](const CornerOverlaySnapshot& a, const CornerOverlaySnapshot& b) {
    if (a.priority != b.priority) return a.priority < b.priority;
    return a.order < b.order;
  });
  return out;
}

bool UiContributionStore::hasAnySessionBadges() const {
  std::scoped_lock lk(mu_);
  for (const auto& pid : plugin_order_) {
    auto it = live_.find(pid);
    if (it != live_.end() && (!it->second.session_badges.empty() || !it->second.registered_session_badges.empty())) {
      return true;
    }
  }
  return false;
}

std::vector<SessionBadgeItem> UiContributionStore::sessionBadgesFor(std::string_view session_id) const {
  std::vector<SessionBadgeItem> out;
  if (session_id.empty()) return out;
  const std::string sid(session_id);
  std::scoped_lock lk(mu_);
  for (const auto& pid : plugin_order_) {
    auto it = live_.find(pid);
    if (it == live_.end()) continue;
    if (auto bit = it->second.session_badges.find(sid); bit != it->second.session_badges.end()) {
      for (const auto& b : bit->second) {
        out.push_back(b);
      }
    }
    for (const auto& b : it->second.registered_session_badges) {
      if (b.session_id == sid) out.push_back(b);
    }
  }
  // 注册项带全局 (priority, order, seq)；旧快照项默认 0 且稳定排序在前，保持原有优先次序
  std::stable_sort(out.begin(), out.end(), [](const SessionBadgeItem& a, const SessionBadgeItem& b) {
    if (a.priority != b.priority) return a.priority < b.priority;
    if (a.order != b.order) return a.order < b.order;
    return a.seq < b.seq;
  });
  if (out.size() > 2) out.resize(2);
  return out;
}

std::vector<DynamicActionItem> UiContributionStore::listDynamicActions(std::string_view slot) const {
  std::vector<DynamicActionItem> out;
  std::scoped_lock lk(mu_);
  for (const auto& pid : plugin_order_) {
    auto it = live_.find(pid);
    if (it == live_.end()) continue;
    for (const auto& act : it->second.dynamic_actions) {
      if (act.slot == slot) out.push_back(act);
    }
  }
  // 注册表投影跨插件按全局 (priority, order, seq) 排序：不再按 plugin_order 把插件块拼在一起
  std::vector<DynamicActionItem> registered;
  for (const auto& pid : plugin_order_) {
    auto it = live_.find(pid);
    if (it == live_.end()) continue;
    for (const auto& act : it->second.registered_dynamic_actions) {
      if (act.slot == slot) registered.push_back(act);
    }
  }
  std::stable_sort(registered.begin(), registered.end(), [](const DynamicActionItem& a, const DynamicActionItem& b) {
    if (a.priority != b.priority) return a.priority < b.priority;
    if (a.order != b.order) return a.order < b.order;
    return a.seq < b.seq;
  });
  out.insert(out.end(), registered.begin(), registered.end());
  // 旧快照项 priority/order 为 0，稳定排序后仍保持原有顺序，并排在等键注册项之前
  std::stable_sort(out.begin(), out.end(), [](const DynamicActionItem& a, const DynamicActionItem& b) {
    if (a.priority != b.priority) return a.priority < b.priority;
    return a.order < b.order;
  });
  return out;
}

std::vector<SessionPanelActivityActionItem> UiContributionStore::sessionPanelActivityActions(
    std::string_view activity_id) const {
  std::vector<SessionPanelActivityActionItem> out;
  if (activity_id.empty()) return out;
  std::scoped_lock lk(mu_);
  for (const auto& pid : plugin_order_) {
    auto it = live_.find(pid);
    if (it == live_.end()) continue;
    for (const auto& act : it->second.session_panel_activity_actions) {
      if (act.activity_id == activity_id) out.push_back(act);
    }
  }
  // 注册表投影跨插件按全局 (priority, order, seq) 排序：不再按 plugin_order 把插件块拼在一起
  std::vector<SessionPanelActivityActionItem> registered;
  for (const auto& pid : plugin_order_) {
    auto it = live_.find(pid);
    if (it == live_.end()) continue;
    for (const auto& act : it->second.registered_activity_actions) {
      if (act.activity_id == activity_id) registered.push_back(act);
    }
  }
  std::stable_sort(registered.begin(), registered.end(),
                   [](const SessionPanelActivityActionItem& a, const SessionPanelActivityActionItem& b) {
                     if (a.priority != b.priority) return a.priority < b.priority;
                     if (a.order != b.order) return a.order < b.order;
                     return a.seq < b.seq;
                   });
  out.insert(out.end(), registered.begin(), registered.end());
  // 旧快照项 priority 为 0：稳定排序保持原有的按 order 展示顺序
  std::stable_sort(out.begin(), out.end(),
                   [](const SessionPanelActivityActionItem& a, const SessionPanelActivityActionItem& b) {
                     if (a.priority != b.priority) return a.priority < b.priority;
                     return a.order < b.order;
                   });
  return out;
}

std::vector<WorkspaceHeaderActionItem> UiContributionStore::listWorkspaceHeaderActions() const {
  std::vector<WorkspaceHeaderActionItem> out;
  std::scoped_lock lk(mu_);
  for (const auto& pid : plugin_order_) {
    auto it = live_.find(pid);
    if (it == live_.end()) continue;
    for (const auto& act : it->second.workspace_header_actions) {
      out.push_back(act);
    }
  }
  // 注册表投影跨插件按全局 (priority, order, seq) 排序：不再按 plugin_order 把插件块拼在一起
  std::vector<WorkspaceHeaderActionItem> registered;
  for (const auto& pid : plugin_order_) {
    auto it = live_.find(pid);
    if (it == live_.end()) continue;
    for (const auto& act : it->second.registered_header_actions) registered.push_back(act);
  }
  std::stable_sort(registered.begin(), registered.end(),
                   [](const WorkspaceHeaderActionItem& a, const WorkspaceHeaderActionItem& b) {
                     if (a.priority != b.priority) return a.priority < b.priority;
                     if (a.order != b.order) return a.order < b.order;
                     return a.seq < b.seq;
                   });
  out.insert(out.end(), registered.begin(), registered.end());
  // 旧快照项 priority 为 0：稳定排序保持原有的按 order 展示顺序
  std::stable_sort(out.begin(), out.end(),
                   [](const WorkspaceHeaderActionItem& a, const WorkspaceHeaderActionItem& b) {
                     if (a.priority != b.priority) return a.priority < b.priority;
                     return a.order < b.order;
                   });
  return out;
}

bool UiContributionStore::hasAnyWorkspaceMarks() const {
  return has_workspace_marks_.load(std::memory_order_acquire);
}

std::vector<WorkspaceMarkItem> UiContributionStore::workspaceMarksFor(std::string_view workspace_id,
                                                                      std::string_view path_key) const {
  std::vector<WorkspaceMarkItem> out;
  if (workspace_id.empty() && path_key.empty()) return out;
  std::scoped_lock lk(mu_);
  for (const auto& pid : plugin_order_) {
    auto it = live_.find(pid);
    if (it == live_.end()) continue;
    auto appendMatching = [&](const std::unordered_map<std::string, std::vector<WorkspaceMarkItem>>& mp) {
      const std::vector<WorkspaceMarkItem>* matched = nullptr;
      if (!workspace_id.empty()) {
        if (auto mit = mp.find(std::string(workspace_id)); mit != mp.end()) matched = &mit->second;
      }
      if (!matched && !path_key.empty()) {
        if (auto mit = mp.find(std::string(path_key)); mit != mp.end()) matched = &mit->second;
      }
      if (!matched) return;
      for (const auto& m : *matched) out.push_back(m);
    };
    appendMatching(it->second.workspace_marks);
    appendMatching(it->second.registered_workspace_marks);
  }
  // 动态注册项按全局 (priority, order, seq)；旧快照项默认 0，稳定排序保持原次序
  std::stable_sort(out.begin(), out.end(), [](const WorkspaceMarkItem& a, const WorkspaceMarkItem& b) {
    if (a.priority != b.priority) return a.priority < b.priority;
    if (a.order != b.order) return a.order < b.order;
    return a.seq < b.seq;
  });
  if (out.size() > 4) out.resize(4);
  return out;
}

std::string UiContributionStore::resolveWorkspaceGroup(const SidebarGroupModeSnapshot& snap,
                                                       std::string_view workspace_id,
                                                       std::string_view path_key) {
  if (!workspace_id.empty()) {
    if (auto it = snap.assignments.find(std::string(workspace_id)); it != snap.assignments.end()) {
      return it->second;
    }
  }
  if (!path_key.empty()) {
    if (auto it = snap.assignments.find(std::string(path_key)); it != snap.assignments.end()) {
      return it->second;
    }
  }
  return {};
}

}  // namespace dsh::plugin
