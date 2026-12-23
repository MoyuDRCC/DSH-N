#include "plugin/services/ui_contribution_store.h"

#include <algorithm>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace dsh::plugin {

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
