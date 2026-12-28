#include "ui/state/app_controller.h"

#include "agent/agent_loop.h"
#include "agent/preset_registry.h"
#include "agent/session_manager.h"
#include "base/crypto.h"
#include "base/time_utils.h"
#include "base/utf.h"
#include "compat/paths.h"
#include "compat/session_export.h"
#include "compat/session_store.h"
#include "plugin/services/action_cards_service.h"
#include "plugin/services/observability_services.h"
#include "plugin/services/read_aloud_service.h"
#include "plugin/services/voice_input_service.h"
#include "plugin/services/worktree_service.h"
#include "ui/model/session_projector.h"
#include "ui/state/session_log_ops.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cwctype>
#include <fstream>

#ifdef _WIN32
#  include <malloc.h>
#endif

namespace dsh::ui {


void AppController::upsertSessionRow(SessionListRow row, bool move_to_front) {
  if (row.id.empty()) return;
  ++sidebar_search_rev_;
  row.running_subagents = subagent_catalog_store_.runningCount(row.id);
  auto it = std::find_if(sessions_.begin(), sessions_.end(),
                         [&](const SessionListRow& r) { return r.id == row.id; });
  if (it == sessions_.end()) {
    if (move_to_front) {
      sessions_.insert(sessions_.begin(), std::move(row));
    } else {
      sessions_.push_back(std::move(row));
    }
    return;
  }
  // 合并新元数据并保留已有条目的运行态/置顶/归档标记，防止竞态插入重复会话行
  if (!row.title.empty()) it->title = std::move(row.title);
  if (!row.cwd.empty()) it->cwd = std::move(row.cwd);
  if (!row.agent_preset.empty()) it->agent_preset = std::move(row.agent_preset);
  if (!row.origin.empty()) it->origin = std::move(row.origin);
  if (!row.parent_session_id.empty()) it->parent_session_id = std::move(row.parent_session_id);
  if (!row.workspace_label.empty()) it->workspace_label = std::move(row.workspace_label);
  if (!row.log_path.empty()) it->log_path = std::move(row.log_path);
  if (row.created_ms > 0) it->created_ms = row.created_ms;
  if (row.modified_ms > it->modified_ms) it->modified_ms = row.modified_ms;
  it->blank = row.blank;
  it->is_seeded = it->is_seeded || row.is_seeded;
  it->title_hydrated = it->title_hydrated || row.title_hydrated;
  it->running_subagents = row.running_subagents;
  if (move_to_front && it != sessions_.begin()) {
    std::rotate(sessions_.begin(), it, it + 1);
  }
}

void AppController::rebuildWorkspaceGroups(const std::vector<compat::WorkspaceRecord>& known_workspaces) {
  workspace_groups_.clear();

  // 侧边栏会话可见性过滤：隐藏从属子会话，空白会话仅当前选中项可见
  auto shouldIncludeInSidebar = [&](const SessionListRow& row) -> bool {
    if (compat::isHiddenChildOrigin(row.origin)) return false;
    if (row.blank && row.id != active_session_id_) return false;
    if (session_filter_mode_ == SessionFilterMode::Active && row.archived) return false;
    if (session_filter_mode_ == SessionFilterMode::Archived && !row.archived) return false;
    return true;
  };

  std::unordered_map<std::string, std::unordered_map<std::string, size_t>> ws_default_order;
  if (session_order_mode_ == SessionOrderMode::Manual) {
    for (const auto& ws : known_workspaces) {
      if (ws.path.empty() || ws.session_ids.empty()) continue;
      auto& ord = ws_default_order[normalizeWorkspacePathKey(ws.path)];
      for (size_t idx = 0; idx < ws.session_ids.size(); ++idx) {
        ord.emplace(ws.session_ids[idx], idx);
      }
    }
  }

  // 按当前排序模式（置顶优先，其后手动顺序或最近更新倒序）整理单组内的会话索引
  auto sortGroupSessions = [&](const std::string& scope_key, std::vector<size_t>& indices) {
    if (session_order_mode_ == SessionOrderMode::Manual) {
      std::unordered_map<std::string, size_t> rank;
      if (auto it = config_.manual_session_orders.find(scope_key);
          it != config_.manual_session_orders.end()) {
        for (size_t i = 0; i < it->second.size(); ++i) rank[it->second[i]] = i;
      } else if (auto wit = ws_default_order.find(scope_key); wit != ws_default_order.end()) {
        rank = wit->second;
      }
      std::stable_sort(indices.begin(), indices.end(), [&](size_t ia, size_t ib) {
        const auto& a = sessions_[ia];
        const auto& b = sessions_[ib];
        if (a.blank != b.blank) return a.blank > b.blank;
        if (a.pinned != b.pinned) return a.pinned > b.pinned;
        const auto ra = rank.find(a.id);
        const auto rb = rank.find(b.id);
        const bool ha = (ra != rank.end());
        const bool hb = (rb != rank.end());
        if (ha != hb) return ha > hb;
        if (ha && hb && ra->second != rb->second) return ra->second < rb->second;
        return a.modified_ms > b.modified_ms;
      });
    } else {
      std::stable_sort(indices.begin(), indices.end(), [&](size_t ia, size_t ib) {
        const auto& a = sessions_[ia];
        const auto& b = sessions_[ib];
        if (a.blank != b.blank) return a.blank > b.blank;
        if (a.pinned != b.pinned) return a.pinned > b.pinned;
        return a.modified_ms > b.modified_ms;
      });
    }
  };

  // 单列表模式（Flat）：不渲染虚拟工作区头，直接展示扁平会话列表
  if (session_group_mode_ == SessionGroupMode::Flat) {
    WorkspaceGroup flat_group;
    flat_group.key = "__flat__";
    flat_group.expanded = true;
    for (size_t i = 0; i < sessions_.size(); ++i) {
      if (shouldIncludeInSidebar(sessions_[i])) {
        flat_group.session_indices.push_back(i);
      }
    }
    sortGroupSessions(flat_group.key, flat_group.session_indices);
    workspace_groups_.push_back(std::move(flat_group));
    schedulePublishWorkspacesEvent();
    return;
  }

  std::vector<WorkspaceGroup> raw_groups;
  std::unordered_map<std::string, size_t> key_to_idx;
  std::unordered_map<std::string, size_t> session_owner_group;
  for (const auto& ws : known_workspaces) {
    if (ws.path.empty()) continue;
    const std::string key = normalizeWorkspacePathKey(ws.path);
    if (key_to_idx.contains(key)) continue;
    const size_t g_idx = raw_groups.size();
    WorkspaceGroup g;
    g.key = key;
    g.workspace_id = ws.id;
    g.created_ms = ws.created_at_ms;
    g.path = ws.path;
    if (!ws.title.empty()) {
      g.name = utf::utf8ToWide(ws.title);
    } else {
      g.name = formatWorkspaceDisplayLabel(ws.path);
      if (g.name.empty()) g.name = utf::utf8ToWide(ws.path);
    }
    for (const auto& sid : ws.session_ids) {
      session_owner_group.emplace(sid, g_idx);
    }
    key_to_idx[key] = g_idx;
    raw_groups.push_back(std::move(g));
  }

  // 按工作区分组会话：成员以 workspace.json 的 sessionIds 为准；
  // 独立收集所有含未归档真实会话的工作区 key，确保 Archived 筛选模式下隐式工作区与「未分组」均准确
  std::unordered_set<std::string> unarchived_ws_keys;
  const bool strict_known_ws = workspace_snapshot_.initialized || !known_workspaces.empty();
  for (size_t i = 0; i < sessions_.size(); ++i) {
    const auto& row = sessions_[i];
    if (compat::isHiddenChildOrigin(row.origin)) continue;
    const bool is_unarchived_real = !row.blank && !row.archived;
    const bool visible = shouldIncludeInSidebar(row);
    if (strict_known_ws) {
      if (auto oit = session_owner_group.find(row.id); oit != session_owner_group.end()) {
        if (is_unarchived_real) unarchived_ws_keys.insert(raw_groups[oit->second].key);
        if (visible) raw_groups[oit->second].session_indices.push_back(i);
        continue;
      }
      if (is_unarchived_real) unarchived_ws_keys.insert("__ungrouped__");
      if (!visible) continue;
      auto uit = key_to_idx.find("__ungrouped__");
      if (uit == key_to_idx.end()) {
        WorkspaceGroup g;
        g.key = "__ungrouped__";
        g.name = std::wstring(tr(L"未分组", L"Ungrouped"));
        key_to_idx[g.key] = raw_groups.size();
        raw_groups.push_back(std::move(g));
        uit = key_to_idx.find("__ungrouped__");
      }
      raw_groups[uit->second].session_indices.push_back(i);
      continue;
    }

    const std::string key = row.cwd.empty() ? std::string("__ungrouped__") : normalizeWorkspacePathKey(row.cwd);
    if (is_unarchived_real) unarchived_ws_keys.insert(key);
    auto it = key_to_idx.find(key);
    if (it == key_to_idx.end()) {
      if (!visible) continue;
      WorkspaceGroup g;
      g.key = key;
      g.path = (key == "__ungrouped__") ? std::string{} : row.cwd;
      g.created_ms = (key == "__ungrouped__") ? 0 : row.created_ms;
      g.name = (key == "__ungrouped__") ? std::wstring(tr(L"未分组", L"Ungrouped")) : row.workspace_label;
      key_to_idx[key] = raw_groups.size();
      raw_groups.push_back(std::move(g));
      it = key_to_idx.find(key);
    }
    if (visible) raw_groups[it->second].session_indices.push_back(i);
  }
  for (auto& g : raw_groups) {
    g.has_unarchived_sessions = unarchived_ws_keys.contains(g.key);
  }

  // 仅显示已归档模式下移除无匹配会话的空工作区
  if (session_filter_mode_ == SessionFilterMode::Archived) {
    raw_groups.erase(
        std::remove_if(raw_groups.begin(), raw_groups.end(),
                       [](const WorkspaceGroup& g) { return g.session_indices.empty(); }),
        raw_groups.end());
  }

  // 确保「未分组」始终排在真实工作区之后
  std::stable_partition(raw_groups.begin(), raw_groups.end(),
                        [](const WorkspaceGroup& g) { return g.key != "__ungrouped__"; });

  const std::string active_ws_key =
      active_workspace_w_.empty() ? std::string{} : normalizeWorkspacePathKey(utf::wideToUtf8(active_workspace_w_));

  // 工作区树模式下先建立父子关系，再计算展开态，保证活动工作区的祖先节点能自动展开
  std::unordered_map<std::string, std::vector<size_t>> children_map;
  std::vector<size_t> roots;
  if (session_group_mode_ == SessionGroupMode::WorkspaceTree) {
    auto isStrictParentPath = [](const std::string& parent, const std::string& child) -> bool {
      if (parent.empty() || parent == "__ungrouped__" || child.size() <= parent.size()) return false;
      if (!child.starts_with(parent)) return false;
      return child[parent.size()] == '/';
    };
    for (size_t i = 0; i < raw_groups.size(); ++i) {
      size_t best_parent = std::string::npos;
      size_t best_len = 0;
      for (size_t j = 0; j < raw_groups.size(); ++j) {
        if (i == j) continue;
        if (isStrictParentPath(raw_groups[j].key, raw_groups[i].key) &&
            raw_groups[j].key.size() > best_len) {
          best_parent = j;
          best_len = raw_groups[j].key.size();
        }
      }
      if (best_parent != std::string::npos) {
        raw_groups[i].parent_key = raw_groups[best_parent].key;
        children_map[raw_groups[best_parent].key].push_back(i);
      } else {
        roots.push_back(i);
      }
    }
  }

  // 计算展开状态：优先读取持久化配置；未记录的工作区默认折叠（仅自动展开当前活动工作区及其未记录祖先）
  std::unordered_map<std::string_view, std::string_view> parent_of;
  if (session_group_mode_ == SessionGroupMode::WorkspaceTree) {
    parent_of.reserve(raw_groups.size());
    for (const auto& g : raw_groups) {
      if (!g.parent_key.empty()) parent_of.emplace(g.key, g.parent_key);
    }
  }
  std::unordered_set<std::string_view> active_ancestor_keys;
  bool any_expanded = false;
  for (auto& g : raw_groups) {
    sortGroupSessions(g.key, g.session_indices);
    bool contains_active = (!active_ws_key.empty() && g.key == active_ws_key) ||
                           (!active_session_id_.empty() &&
                            std::any_of(g.session_indices.begin(), g.session_indices.end(),
                                        [&](size_t idx) { return sessions_[idx].id == active_session_id_; }));
    if (contains_active) {
      for (std::string_view anc = g.parent_key; !anc.empty(); ) {
        active_ancestor_keys.insert(anc);
        auto pit = parent_of.find(anc);
        anc = (pit != parent_of.end()) ? pit->second : std::string_view{};
      }
    }
    auto eit = config_.workspace_expanded.find(g.key);
    g.expanded = (eit != config_.workspace_expanded.end()) ? eit->second : contains_active;
    if (g.expanded) any_expanded = true;
  }
  for (auto& g : raw_groups) {
    // 仅自动展开未在配置中显式记录折叠状态的祖先目录，尊重用户手动折叠操作
    if (active_ancestor_keys.contains(g.key) && !config_.workspace_expanded.contains(g.key)) {
      g.expanded = true;
      any_expanded = true;
    }
  }
  if (!any_expanded && !raw_groups.empty() && config_.workspace_expanded.empty()) {
    raw_groups.front().expanded = true;
  }

  if (session_group_mode_ == SessionGroupMode::WorkspaceTree) {
    auto emitTree = [&](auto&& self_fn, size_t idx, int depth) -> void {
      const std::string cur_key = raw_groups[idx].key;
      raw_groups[idx].depth = depth;
      workspace_groups_.push_back(std::move(raw_groups[idx]));
      if (auto cit = children_map.find(cur_key); cit != children_map.end()) {
        for (size_t child_idx : cit->second) {
          self_fn(self_fn, child_idx, depth + 1);
        }
      }
    };
    for (size_t r : roots) emitTree(emitTree, r, 0);
    schedulePublishWorkspacesEvent();
    return;
  }

  workspace_groups_ = std::move(raw_groups);
  schedulePublishWorkspacesEvent();
}

void AppController::startInitialLoad(std::string initial_session_id,
                                     std::string initial_dock_schedule_id) {
  if (initial_load_started_.exchange(true, std::memory_order_acq_rel)) return;
  // Registry 未就绪时绝不进入会话扫描/空快照 finalize，否则会把 workspace 空/未初始化误当有效状态并回退 cwd 分组。
  if (!workspace_registry_startup_error_.empty() || !workspace_registry_ || !workspace_registry_->isOpen()) {
    if (workspace_registry_startup_error_.empty()) workspace_registry_startup_error_ = "workspace registry is not opened";
    return;
  }
  auto self = shared_from_this();
  {
    std::weak_ptr<AppController> weak = self;
    workspace_registry_sub_ = workspace_registry_->subscribe([weak](const agent::DomainChange&) {
      if (auto s = weak.lock()) {
        s->postUi([weak]() {
          if (auto live = weak.lock()) live->refreshWorkspaceStateFromRegistry();
        }, el::PostScope::Recompose);
      }
    });
  }

  // 凭据列表仅设置/模型页使用，独立异步加载不阻塞左侧会话首屏
  pool_.post([self]() {
    if (self->app_stop_.stop_requested()) return;
    auto cred_refs = self->cred_store_->listManagedRefs();
    if (!cred_refs) return;
    std::weak_ptr<AppController> weak = self;
    self->postUi([weak, refs = std::move(cred_refs.value())]() mutable {
      if (auto s = weak.lock()) {
        s->managed_cred_refs_ = std::move(refs);
      }
    }, el::PostScope::Recompose);
  });

  pool_.post([self, initial_session_id = std::move(initial_session_id),
              initial_dock_schedule_id = std::move(initial_dock_schedule_id)]() {
    if (self->app_stop_.stop_requested()) return;
    auto ws_snap = self->workspace_registry_->isOpen()
        ? Result<compat::WorkspaceSnapshot>(self->workspace_registry_->compatSnapshot())
        : Result<compat::WorkspaceSnapshot>(Error::make(ErrorDomain::Format, "WORKSPACE_REGISTRY_NOT_OPENED",
            "workspace registry failed to open; workspace state is unavailable"));
    auto project_dirs = self->session_store_->listProjectDirs();

    struct InitialScanShared {
      compat::WorkspaceSnapshot snap_copy;
      std::vector<compat::WorkspaceRecord> known_ws;
      std::string default_ws_path;
      std::unordered_set<std::string> pinned_set;
      std::unordered_set<std::string> archived_set;
      std::vector<std::filesystem::path> project_dirs;
      std::vector<std::vector<compat::SessionSummary>> shard_summaries;
      std::vector<std::vector<SessionListRow>> shard_rows;
      std::vector<std::vector<bool>> shard_has_cached_blank;
      std::vector<std::vector<bool>> shard_has_cached_prompt;
      std::atomic<size_t> remaining{0};
      std::string initial_session_id;
      std::string initial_dock_schedule_id;
    };

    auto shared = std::make_shared<InitialScanShared>();
    shared->initial_session_id = initial_session_id;
    shared->initial_dock_schedule_id = initial_dock_schedule_id;
    shared->project_dirs = std::move(project_dirs);

    if (ws_snap) {
      shared->snap_copy = std::move(ws_snap.value());
      if (shared->snap_copy.default_workspace_id.has_value()) {
        auto dit = shared->snap_copy.workspaces.find(*shared->snap_copy.default_workspace_id);
        if (dit != shared->snap_copy.workspaces.end()) shared->default_ws_path = dit->second.path;
      }
      for (const auto& wid : shared->snap_copy.workspace_ids) {
        if (auto it = shared->snap_copy.workspaces.find(wid); it != shared->snap_copy.workspaces.end()) {
          shared->known_ws.push_back(it->second);
        }
      }
      if (shared->known_ws.empty()) {
        for (const auto& [_, rec] : shared->snap_copy.workspaces) shared->known_ws.push_back(rec);
      }
      if (shared->default_ws_path.empty() && !shared->known_ws.empty()) {
        shared->default_ws_path = shared->known_ws.front().path;
      }
      shared->pinned_set.insert(shared->snap_copy.pinned_session_ids.begin(),
                                shared->snap_copy.pinned_session_ids.end());
      shared->archived_set.insert(shared->snap_copy.archived_session_ids.begin(),
                                  shared->snap_copy.archived_session_ids.end());
    }

    auto finalizeScan = [self, shared]() {
      if (self->app_stop_.stop_requested()) return;
      size_t total_count = 0;
      for (const auto& v : shared->shard_summaries) total_count += v.size();
      // 上游首启语义：工作区与会话历史都为空时，才在常规登记之外创建默认工作区
      if (total_count == 0 && shared->snap_copy.workspace_ids.empty() &&
          shared->snap_copy.workspaces.empty()) {
        auto prepared = self->workspace_registry_->initializeDefault();
        if (prepared && prepared.value().has_value()) {
          shared->snap_copy = self->workspace_registry_->compatSnapshot();
          shared->known_ws.clear();
          shared->default_ws_path.clear();
          for (const auto& wid : shared->snap_copy.workspace_ids) {
            if (auto it = shared->snap_copy.workspaces.find(wid); it != shared->snap_copy.workspaces.end()) {
              shared->known_ws.push_back(it->second);
            }
          }
          if (shared->known_ws.empty()) {
            for (const auto& [_, rec] : shared->snap_copy.workspaces) shared->known_ws.push_back(rec);
          }
          if (shared->snap_copy.default_workspace_id.has_value()) {
            auto dit = shared->snap_copy.workspaces.find(*shared->snap_copy.default_workspace_id);
            if (dit != shared->snap_copy.workspaces.end()) shared->default_ws_path = dit->second.path;
          }
          if (shared->default_ws_path.empty() && !shared->known_ws.empty()) {
            shared->default_ws_path = shared->known_ws.front().path;
          }
        } else if (!prepared) {
          self->postUi([self, msg = utf::utf8ToWide(prepared.error().message)]() {
            self->showSidebarToast(msg, ToastTone::Warning);
          }, el::PostScope::Recompose);
        }
      }

      std::vector<compat::SessionSummary> all_summaries;
      all_summaries.reserve(total_count);
      struct PendingRow {
        SessionListRow row;
        int64_t file_mtime_ms = 0;
        bool has_cached_blank = false;
        bool has_cached_prompt = false;
      };
      std::vector<PendingRow> pending;
      pending.reserve(total_count);

      for (size_t s = 0; s < shared->shard_summaries.size(); ++s) {
        auto& sums = shared->shard_summaries[s];
        auto& rws = shared->shard_rows[s];
        const auto& hcb = shared->shard_has_cached_blank[s];
        const auto& hcp = shared->shard_has_cached_prompt[s];
        for (size_t i = 0; i < rws.size(); ++i) {
          pending.push_back(PendingRow{std::move(rws[i]), sums[i].modified_ms, hcb[i], hcp[i]});
        }
        all_summaries.insert(all_summaries.end(),
                             std::make_move_iterator(sums.begin()),
                             std::make_move_iterator(sums.end()));
      }

      if (self->session_mgr_ && !all_summaries.empty()) {
        std::sort(all_summaries.begin(), all_summaries.end(),
                  [](const compat::SessionSummary& a, const compat::SessionSummary& b) {
                    return a.modified_ms > b.modified_ms;
                  });
        self->session_mgr_->seedSummaries(all_summaries);
      }

      // 按最近活跃时间排序后，仅对极少数（<=8）最新且缺少 projcache 的小文件同步读 64KB 预览，
      // 确保顶部刚创建的空白/未缓存会话立即准确过滤，其余冷会话交由后台 hydrateColdSessionTitlesAsync 异步补全
      std::sort(pending.begin(), pending.end(), [](const PendingRow& a, const PendingRow& b) {
        return std::max(a.row.modified_ms, a.file_mtime_ms) > std::max(b.row.modified_ms, b.file_mtime_ms);
      });
      size_t sync_preview_reads = 0;
      std::vector<SessionListRow> rows;
      rows.reserve(pending.size());
      for (auto& p : pending) {
        auto& r = p.row;
        const bool need_small_meta = (!p.has_cached_blank && r.file_bytes <= 65536u);
        const bool should_hydrate_title = !compat::isHiddenChildOrigin(r.origin) || compat::isSideOrigin(r.origin);
        // 同步 8 条热预览配额仅分配给默认可见活跃会话，避免归档或侧会话挤占首屏槽位
        const bool visible_active = !r.archived && !compat::isHiddenChildOrigin(r.origin);
        if (visible_active && (!r.title_hydrated || need_small_meta) && sync_preview_reads < 8u) {
          ++sync_preview_reads;
          const auto preview = self->session_store_->readListPreview(r.log_path);
          if (!r.title_hydrated) {
            r.title = !preview.title.empty()
                          ? utf::utf8ToWide(preview.title)
                          : utf::utf8ToWide(r.id.size() > 28 ? r.id.substr(0, 28) : r.id);
            r.title_hydrated = true;
          }
          if (!p.has_cached_blank && r.file_bytes <= 65536u) {
            r.blank = !preview.has_turn_start;
          }
          if (!p.has_cached_prompt && preview.last_prompt_at_ms > r.modified_ms) {
            r.modified_ms = preview.last_prompt_at_ms;
          }
        } else {
          if (!r.title_hydrated) {
            r.title = utf::utf8ToWide(r.id.size() > 28 ? r.id.substr(0, 28) : r.id);
          } else if (should_hydrate_title && need_small_meta) {
            r.title_hydrated = false;
          }
        }
        rows.push_back(std::move(r));
      }

      std::stable_sort(rows.begin(), rows.end(), [](const SessionListRow& a, const SessionListRow& b) {
        if (a.blank != b.blank) return a.blank > b.blank;
        if (a.pinned != b.pinned) return a.pinned > b.pinned;
        return a.modified_ms > b.modified_ms;
      });

      std::weak_ptr<AppController> weak_self = self;
      self->postUi([weak_self, snap_copy = std::move(shared->snap_copy), rows = std::move(rows),
                    known_ws = std::move(shared->known_ws),
                    default_ws_path = std::move(shared->default_ws_path),
                    initial_session_id = std::move(shared->initial_session_id),
                    initial_dock_schedule_id = std::move(shared->initial_dock_schedule_id)]() mutable {
        auto self = weak_self.lock();
        if (!self) return;
        self->workspace_snapshot_ = std::move(snap_copy);
        {
          std::lock_guard<std::mutex> lk(self->archived_sessions_sync_->mu);
          self->archived_sessions_sync_->ids.clear();
          for (const auto& id : self->workspace_snapshot_.archived_session_ids) {
            self->archived_sessions_sync_->ids.insert(id);
          }
        }
        for (auto& row : rows) row.running_subagents = self->subagent_catalog_store_.runningCount(row.id);
        self->sessions_ = std::move(rows);
        ++self->sidebar_search_rev_;
        // 恢复持久化的未读标记并裁剪已删除、已归档、空白或隐藏子会话的过期 ID，避免配置无限增长
        if (!self->config_.unread_session_ids.empty()) {
          std::unordered_set<std::string> persisted_unread(
              self->config_.unread_session_ids.begin(), self->config_.unread_session_ids.end());
          std::vector<std::string> pruned;
          pruned.reserve(persisted_unread.size());
          for (auto& r : self->sessions_) {
            if (!r.archived && !r.blank && !compat::isHiddenChildOrigin(r.origin) &&
                persisted_unread.contains(r.id)) {
              r.unread = true;
              pruned.push_back(r.id);
            }
          }
          if (pruned.size() != self->config_.unread_session_ids.size()) {
            self->config_.unread_session_ids = std::move(pruned);
            self->persistConfigAsync();
          }
        }
        self->known_workspaces_ = std::move(known_ws);
        self->syncScheduledItemsFromService();
        if (!default_ws_path.empty()) {
          self->active_workspace_w_ = utf::utf8ToWide(default_ws_path);
          self->active_workspace_id_ = (self->workspace_snapshot_.default_workspace_id.has_value() &&
              self->workspace_snapshot_.workspaces.contains(*self->workspace_snapshot_.default_workspace_id))
              ? *self->workspace_snapshot_.default_workspace_id
              : (self->known_workspaces_.empty() ? std::string{} : self->known_workspaces_.front().id);
          self->resolveActiveWorld();
        }
        self->workspace_initial_scan_done_ = true;
        self->rebuildWorkspaceGroups(self->known_workspaces_);
        self->dock_state_.setDefaultExpandedDir(L"src", true);
        self->loading_sessions_ = false;
        self->refreshWorkspaceFiles();
        self->hydrateColdSessionTitlesAsync();
        if (self->account_ctrl_->snapshot().signed_in) {
          self->refreshAccountDetails();
        }
        if (!initial_session_id.empty()) {
          self->selectSession(initial_session_id);
        }
        if (!initial_dock_schedule_id.empty()) {
          self->openScheduleTaskInDock(initial_dock_schedule_id);
        }
      }, el::PostScope::Recompose);
    };

    if (shared->project_dirs.empty()) {
      finalizeScan();
      return;
    }

    // 按项目目录轮询分片投递至已有线程池，4 路并行扫描 .zstd 首帧与零 DOM SAX 投影缓存（无阻塞等待）
    const size_t shard_count = std::min<size_t>(4u, shared->project_dirs.size());
    shared->shard_summaries.resize(shard_count);
    shared->shard_rows.resize(shard_count);
    shared->shard_has_cached_blank.resize(shard_count);
    shared->shard_has_cached_prompt.resize(shard_count);
    shared->remaining.store(shard_count, std::memory_order_release);

    auto runShard = [self, shared, shard_count, finalizeScan](size_t shard_idx) {
      auto& out_sums = shared->shard_summaries[shard_idx];
      auto& out_rows = shared->shard_rows[shard_idx];
      auto& out_hcb = shared->shard_has_cached_blank[shard_idx];
      auto& out_hcp = shared->shard_has_cached_prompt[shard_idx];

      for (size_t i = shard_idx; i < shared->project_dirs.size(); i += shard_count) {
        if (self->app_stop_.stop_requested()) break;
        auto batch = self->session_store_->listSessionsInProjectDir(shared->project_dirs[i]);
        out_sums.reserve(out_sums.size() + batch.size());
        out_rows.reserve(out_rows.size() + batch.size());
        out_hcb.reserve(out_hcb.size() + batch.size());
        out_hcp.reserve(out_hcp.size() + batch.size());
        for (auto& s : batch) {
          SessionListRow r;
          r.id = s.header.id;
          r.cwd = s.header.cwd.value_or("");
          r.agent_preset = s.header.agent_preset.value_or("");
          r.origin = s.header.origin.value_or("");
          r.parent_session_id = s.header.parent_session.value_or("");
          r.is_seeded = s.header.is_seeded;
          r.log_path = s.log_path;
          r.version = s.physical_version;
          r.file_bytes = s.file_bytes;
          r.created_ms = s.header.created_at_ms;
          r.pinned = shared->pinned_set.contains(r.id);
          r.archived = shared->archived_set.contains(r.id);

          int64_t updated_ms = r.created_ms;
          const auto cached = self->workspace_store_->readCachedSessionMeta(r.id);
          const bool has_cached_blank = cached.has_value() && cached->blank.has_value();
          const bool has_cached_prompt_at = cached.has_value() && cached->last_prompt_at_ms.has_value();
          if (has_cached_blank) r.blank = *cached->blank;
          if (has_cached_prompt_at) updated_ms = std::max(updated_ms, *cached->last_prompt_at_ms);

          if (cached.has_value() && cached->title.has_value() && !cached->title->empty()) {
            r.title = utf::utf8ToWide(*cached->title);
            r.title_hydrated = true;
          } else {
            r.title_hydrated = false;
          }

          r.modified_ms = (updated_ms > 0) ? updated_ms : (s.modified_ms > 0 ? s.modified_ms : r.created_ms);
          if (!r.cwd.empty()) {
            r.workspace_label = formatWorkspaceDisplayLabel(r.cwd);
            if (r.workspace_label.empty()) r.workspace_label = utf::utf8ToWide(r.cwd);
          } else {
            r.workspace_label = L"未分组";
          }

          out_sums.push_back(std::move(s));
          out_rows.push_back(std::move(r));
          out_hcb.push_back(has_cached_blank);
          out_hcp.push_back(has_cached_prompt_at);
        }
      }

      if (shared->remaining.fetch_sub(1u, std::memory_order_acq_rel) == 1u) {
        finalizeScan();
      }
    };

    for (size_t s = 1; s < shard_count; ++s) {
      self->pool_.post([runShard, s]() { runShard(s); });
    }
    runShard(0);
  });
}

void AppController::hydrateColdSessionTitlesAsync() {
  std::vector<std::pair<std::string, std::filesystem::path>> pending;
  for (const auto& r : sessions_) {
    const bool want_title = !compat::isHiddenChildOrigin(r.origin) || compat::isSideOrigin(r.origin);
    if (!r.title_hydrated && want_title && !r.log_path.empty()) {
      pending.emplace_back(r.id, r.log_path);
    }
  }
  if (pending.empty()) return;

  auto self = shared_from_this();
  hydrateColdTitlesAsync(
      pool_, session_store_, workspace_store_, std::move(pending), app_stop_.get_token(),
      [self](std::vector<ColdSessionMeta> batch) {
        self->postUi([self, batch = std::move(batch)]() {
          std::unordered_map<std::string, ColdSessionMeta> meta_map;
          meta_map.reserve(batch.size());
          for (auto& item : batch) meta_map.emplace(item.id, std::move(item));
          bool need_rebuild = false;
          for (auto& r : self->sessions_) {
            if (auto it = meta_map.find(r.id); it != meta_map.end()) {
              const auto& m = it->second;
              if (!m.title.empty()) r.title = m.title;
              r.title_hydrated = true;
              if (m.last_prompt_at_ms > r.modified_ms) {
                r.modified_ms = m.last_prompt_at_ms;
                need_rebuild = true;
              }
              if (r.file_bytes <= 65536u && r.blank != m.blank) {
                r.blank = m.blank;
                if (r.blank && r.unread) self->setSessionUnread(r.id, false);
                need_rebuild = true;
              }
            }
          }
          self->bumpSidebarSearchRev();
          if (need_rebuild) self->rebuildWorkspaceGroups(self->known_workspaces_);
        }, el::PostScope::Recompose);
      });
}

bool AppController::isSessionActivelyExecuting(const std::string& session_id) const noexcept {
  if (session_id.empty()) return false;
  if (auto run = findRunState(session_id)) {
    std::scoped_lock rlk(run->mu);
    if (run->running) return true;
  }
  if (session_mgr_) {
    if (auto live = session_mgr_->findLiveSession(session_id)) {
      if (live->isActivelyRunning()) {
        return true;
      }
    }
  }
  for (const auto& r : sessions_) {
    if (r.id == session_id) return r.running_bg;
  }
  return false;
}

std::unordered_set<std::string> AppController::collectLiveRunningSessionIds() const {
  std::unordered_set<std::string> ids;
  {
    std::scoped_lock lk(active_runs_mu_);
    for (const auto& [sid, run] : active_runs_) {
      if (!run) continue;
      std::scoped_lock rlk(run->mu);
      if (run->running) ids.insert(sid);
    }
  }
  if (!active_session_id_.empty() && session_mgr_ && !ids.contains(active_session_id_)) {
    if (auto live = session_mgr_->findLiveSession(active_session_id_); live && live->isActivelyRunning()) {
      ids.insert(active_session_id_);
    }
  }
  return ids;
}

void AppController::syncSubagentCatalogDerived() {
  active_spawned_subagents_ =
      active_session_id_.empty() ? std::vector<SubagentSpawnRecord>{}
                                : subagent_catalog_store_.recordsFor(active_session_id_);
  for (auto& row : sessions_) {
    row.running_subagents = subagent_catalog_store_.runningCount(row.id);
    // 子会话行可能以 session id 作为占位标题；catalog 到达后同步角色名，供祖先面包屑与重开页使用。
    const std::wstring idw = utf::utf8ToWide(row.id);
    // 会话摘要会把 raw id 截成前缀，因此用前缀匹配识别占位标题。
    if (row.origin == "subagent" && (row.title.empty() || (row.title.size() <= idw.size() && idw.compare(0, row.title.size(), row.title) == 0))) {
      if (const auto* ce = subagent_catalog_store_.findEntryByChild(row.id)) {
        if (!ce->label.empty()) row.title = ce->label;
        else if (!ce->name.empty()) row.title = ce->name;
      }
    }
  }
  if (active_subagent_lineage_.is_subagent) {
    const std::string parent_id = active_subagent_lineage_.parent_session_id;
    if (!parent_id.empty()) {
      active_subagent_lineage_.siblings = subagent_catalog_store_.recordsFor(parent_id);
      for (const auto& sibling : active_subagent_lineage_.siblings) {
        if (sibling.child_session_id != active_session_id_) continue;
        active_subagent_lineage_.self_running = sibling.running;
        if (!sibling.role_title.empty()) active_subagent_lineage_.self_role = sibling.role_title;
        if (!sibling.agent_type.empty()) active_subagent_lineage_.self_agent_type = sibling.agent_type;
        if (!sibling.mode.empty() && sibling.mode != "unknown") {
          active_subagent_lineage_.mode = sibling.mode;
          active_subagent_lineage_.continuable = sibling.mode == "continuable";
          subagent_continuable_cache_[active_session_id_] = active_subagent_lineage_.continuable;
        }
        break;
      }
    }
    active_subagent_lineage_.children = subagent_catalog_store_.recordsFor(active_session_id_);
  }
}

void AppController::refreshSubagentLineageAsync(const std::string& session_id) {
  auto it = std::find_if(sessions_.begin(), sessions_.end(),
                         [&](const SessionListRow& r) { return r.id == session_id; });
  if (it == sessions_.end() || it->origin != "subagent" || it->parent_session_id.empty()) {
    active_subagent_lineage_ = SubagentLineageView{};
    return;
  }

  // 子会话在 sessions_ 中可能只有 session id 作为标题；面包屑优先用共享 catalog 的 role/name。
  auto catalog_title = [this](const std::string& sid, std::wstring fallback) {
    if (const auto* ce = subagent_catalog_store_.findEntryByChild(sid)) {
      if (!ce->label.empty()) return ce->label;
      if (!ce->name.empty()) return ce->name;
    }
    return fallback;
  };
  SubagentLineageView init_lin;
  init_lin.is_subagent = true;
  init_lin.parent_session_id = it->parent_session_id;
  init_lin.self_role = catalog_title(session_id, it->title);
  auto pit = std::find_if(sessions_.begin(), sessions_.end(),
                          [&](const SessionListRow& r) { return r.id == init_lin.parent_session_id; });
  std::filesystem::path parent_log;
  if (pit != sessions_.end()) {
    init_lin.parent_title = pit->title;
    parent_log = pit->log_path;
  } else {
    init_lin.parent_title = std::wstring(tr(L"主会话", L"Parent Session"));
  }
  init_lin.parent_title = catalog_title(init_lin.parent_session_id, init_lin.parent_title);
  // 多级血缘：沿 parent_session_id 构造从根到祖父的可点击面包屑（直接父仍由 parent_title 呈现）。
  {
    std::vector<SubagentLineageCrumb> reversed;
    std::string cur = it->parent_session_id;
    for (int guard = 0; !cur.empty() && guard < 64; ++guard) {
      auto cit = std::find_if(sessions_.begin(), sessions_.end(),
                              [&](const SessionListRow& r) { return r.id == cur; });
      if (cit == sessions_.end()) break;
      reversed.push_back(SubagentLineageCrumb{cit->id, catalog_title(cit->id, cit->title.empty() ? std::wstring(tr(L"会话", L"Session")) : cit->title)});
      if (cit->origin != "subagent" && cit->origin != "side") break;
      const std::string next = cit->parent_session_id;
      if (next.empty() || next == session_id || std::any_of(reversed.begin(), reversed.end(),
                                      [&](const SubagentLineageCrumb& c) { return c.session_id == next; })) break;
      cur = next;
    }
    std::reverse(reversed.begin(), reversed.end());
    if (!reversed.empty() && reversed.back().session_id == it->parent_session_id) reversed.pop_back();
    init_lin.ancestors = std::move(reversed);
  }
  active_subagent_lineage_ = init_lin;
  if (parent_log.empty()) return;

  const std::string parent_id = init_lin.parent_session_id;
  const std::string ws_utf8 = utf::wideToUtf8(active_workspace_w_);
  auto self = shared_from_this();
  pool_.post([self, session_id, parent_id, parent_log, ws_utf8]() mutable {
    auto res = self->projectSessionLogFile(parent_log, parent_id, ws_utf8, false);
    if (!res) return;
    auto& pview = res.value();
    self->postUi([self, session_id, parent_id, ptitle = pview.title,
                  spawns = std::move(pview.spawned_subagents)]() mutable {
      if (self->active_session_id_ != session_id) return;
      self->active_subagent_lineage_.is_subagent = true;
      self->active_subagent_lineage_.parent_session_id = parent_id;
      if (!ptitle.empty()) self->active_subagent_lineage_.parent_title = ptitle;
      // 父会话投影标题可能仍是 session id：再用 catalog 的 role/name 校正一次。
      if (const auto* pe = self->subagent_catalog_store_.findEntryByChild(parent_id)) {
        if (!pe->label.empty()) self->active_subagent_lineage_.parent_title = pe->label;
        else if (!pe->name.empty()) self->active_subagent_lineage_.parent_title = pe->name;
      }
      const bool parent_live = self->isSessionActivelyExecuting(parent_id);
      for (auto& sp : spawns) {
        if (sp.running && !parent_live && !self->isSessionActivelyExecuting(sp.child_session_id)) {
          sp.running = false;
        }
      }
      // 父会话完整目录进入共享事实源；不去清活动子自己的目录，也不影响其它父行。
      self->subagent_catalog_store_.replaceProjection(parent_id, spawns);
      for (const auto& sp : spawns) {
        if (sp.child_session_id == session_id) {
          if (!sp.role_title.empty()) self->active_subagent_lineage_.self_role = sp.role_title;
          self->active_subagent_lineage_.self_agent_type = sp.agent_type;
          self->active_subagent_lineage_.self_running = sp.running;
          self->active_subagent_lineage_.mode = sp.mode.empty() ? "unknown" : sp.mode;
          const bool cont = (sp.mode == "continuable");
          self->active_subagent_lineage_.continuable = cont;
          self->subagent_continuable_cache_[session_id] = cont;
        }
      }
      self->syncSubagentCatalogDerived();
    }, el::PostScope::Recompose);
  });
}

void AppController::saveCurrentSessionDraft() {
  const std::string key = active_session_id_.empty() ? "__hero__" : active_session_id_;
  if (composer_draft_.empty() && pending_attachments_.empty() && !pending_quote_chip_.has_value()) {
    session_drafts_.erase(key);
  } else {
    session_drafts_[key] = SessionDraftState{composer_draft_, pending_attachments_, pending_quote_chip_};
  }
  persistUiPrefsJsonAsync();
}

void AppController::restoreSessionDraft(std::string_view session_id) {
  const std::string key = session_id.empty() ? "__hero__" : std::string(session_id);
  if (auto it = session_drafts_.find(key); it != session_drafts_.end()) {
    composer_draft_ = it->second.draft;
    pending_attachments_ = it->second.attachments;
    pending_quote_chip_ = it->second.quote_chip;
  } else {
    composer_draft_.clear();
    pending_attachments_.clear();
    pending_quote_chip_.reset();
  }
  composer_caret_pos_ = -1;
}

void AppController::offloadActiveSessionBuffersAsync() {
  earlier_prompts_.clear();
  if (active_items_.empty() && collapsed_groups_.empty() && active_turn_nav_.empty() &&
      active_todos_.empty() && trajectory_rows_.empty() && active_spawned_subagents_.empty() &&
      user_collapsed_overrides_.empty()) {
    return;
  }
  struct OldSessionBuffers {
    std::vector<ChatDisplayItem> items;
    std::unordered_map<uint64_t, bool> collapsed;
    std::vector<TurnNavItem> nav;
    std::vector<TodoItemView> todos;
    std::vector<TrajectoryRow> traj;
    std::vector<SubagentSpawnRecord> subs;
    std::unordered_map<uint64_t, bool> overrides;
  };
  auto trash = std::make_shared<OldSessionBuffers>();
  trash->items = std::move(active_items_);
  trash->collapsed = std::move(collapsed_groups_);
  trash->nav = std::move(active_turn_nav_);
  trash->todos = std::move(active_todos_);
  trash->traj = std::move(trajectory_rows_);
  trash->subs = std::move(active_spawned_subagents_);
  trash->overrides = std::move(user_collapsed_overrides_);
  active_items_.clear();
  collapsed_groups_.clear();
  active_turn_nav_.clear();
  active_todos_.clear();
  active_goal_.reset();
  trajectory_rows_.clear();
  active_spawned_subagents_.clear();
  user_collapsed_overrides_.clear();
  live_turn_prefix_.valid = false;
  ++trajectory_load_gen_;
  trajectory_loading_ = false;
  pool_.post([trash = std::move(trash)]() mutable {
    trash.reset();
  });
  scheduleDeferredHeapTrim();
}

// 流式导出当前会话规范 V4 归档 ZIP（含全部子代理与附件）或单文件 Markdown / JSONL / JSON
void AppController::exportActiveSessionLog() {
  exportSessionLogById(active_session_id_, active_log_path_);
}

void AppController::exportSessionLogById(std::string session_id, std::filesystem::path log_path) {
  if (log_path.empty() && !session_id.empty()) {
    for (const auto& r : sessions_) {
      if (r.id == session_id) {
        log_path = r.log_path;
        break;
      }
    }
  }
  if (log_path.empty()) {
    showSidebarToast(std::wstring(tr(L"当前会话尚未产生可导出的日志", L"No session log available to export")),
                     ToastTone::Neutral);
    return;
  }
  el::ui::FileDialogOptions opt;
  opt.mode = el::ui::FileDialogMode::SaveFile;
  opt.multiple = false;
  opt.title = std::wstring(tr(L"导出会话日志", L"Export session log"));
  opt.defaultName = utf::utf8ToWide(compat::sessionArchiveZipFilename(session_id.empty() ? "session" : session_id));
  const std::wstring target_ws = workspacePathForSession(session_id);
  if (!target_ws.empty() && !target_ws.starts_with(L"ssh://")) {
    opt.initialDir = target_ws;
  }
  opt.filters = {
      {L"ZIP Archive (*.zip)", L"zip"},
      {L"Markdown (*.md)", L"md"},
      {L"JSONL (*.jsonl)", L"jsonl"},
      {L"JSON (*.json)", L"json"},
  };
  auto chosen = el::ui::showFileDialog(opt);
  if (chosen.empty() || chosen.front().empty()) return;

  const std::filesystem::path dst_path(chosen.front());
  const std::string cmd_id = "cmd-" + crypto::randomUuidV4().substr(0, 8);
  auto self = shared_from_this();
  pool_.submit([self, sid = std::move(session_id), src_log = std::move(log_path), dst_path, cmd_id]() {
    auto loaded = self->session_store_->readSession(src_log);
    if (!loaded) {
      const std::string err = loaded.error().message;
      self->recordCommandAuditAsync(sid, src_log, cmd_id, "export", {}, "/export", false, err);
      self->postUi([self, err]() {
        self->showSidebarToast(
            std::wstring(self->tr(L"导出会话日志失败: ", L"Failed to export session log: ")) + utf::utf8ToWide(err),
            ToastTone::Warning);
      }, el::PostScope::Recompose);
      return;
    }

    auto ext = dst_path.extension().string();
    std::transform(ext.begin(), ext.end(), ext.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    if (ext == ".zip" || ext.empty()) {
      compat::SessionArchiveExportInput in;
      in.root.header = std::move(loaded.value().header);
      in.root.events = std::move(loaded.value().events);
      in.attachments = self->att_store_.get();
      if (self->session_mgr_ && !sid.empty()) {
        for (const auto& sub : self->session_mgr_->collectSubagentDescendants(sid)) {
          if (sub.log_path.empty()) continue;
          if (auto sub_loaded = self->session_store_->readSession(sub.log_path); sub_loaded) {
            in.subagents.push_back({std::move(sub_loaded.value().header), std::move(sub_loaded.value().events)});
          }
        }
      }
      auto zres = compat::exportSessionArchiveZip(in, dst_path);
      if (!zres) {
        const std::string err = zres.error().message;
        self->recordCommandAuditAsync(sid, src_log, cmd_id, "export", {}, "/export", false, err);
        self->postUi([self, err]() {
          self->showSidebarToast(
              std::wstring(self->tr(L"导出会话归档失败: ", L"Failed to export session archive: ")) +
                  utf::utf8ToWide(err),
              ToastTone::Warning);
        }, el::PostScope::Recompose);
        return;
      }
      const auto st = zres.value();
      const size_t att_cnt = st.media_count + st.file_count;
      const std::string audit_msg = "Exported ZIP (" + std::to_string(st.session_count) + " sessions, " +
                                    std::to_string(att_cnt) + " attachments)";
      self->recordCommandAuditAsync(sid, src_log, cmd_id, "export", {}, "/export", true, audit_msg);
      self->postUi([self, st, att_cnt]() {
        std::wstring msg;
        if (self->isEnglish()) {
          msg = L"Session archive exported (" + std::to_wstring(st.session_count) + L" session(s), " +
                std::to_wstring(att_cnt) + L" attachment(s))";
          if (st.missing_attachment_count > 0) {
            msg += L", " + std::to_wstring(st.missing_attachment_count) + L" missing";
          }
        } else {
          msg = L"已导出会话归档（" + std::to_wstring(st.session_count) + L" 个会话，" +
                std::to_wstring(att_cnt) + L" 个附件）";
          if (st.missing_attachment_count > 0) {
            msg += L"，" + std::to_wstring(st.missing_attachment_count) + L" 个附件缺失";
          }
        }
        self->showSidebarToast(std::move(msg), ToastTone::Success);
      }, el::PostScope::Recompose);
      return;
    }

    compat::SessionExportFormat fmt = compat::SessionExportFormat::Jsonl;
    if (ext == ".md" || ext == ".markdown") fmt = compat::SessionExportFormat::Markdown;
    else if (ext == ".json") fmt = compat::SessionExportFormat::Json;

    const std::string payload = compat::exportSessionLog(loaded.value().header, loaded.value().events, fmt);
    std::ofstream out(compat::toNativeLongPath(dst_path), std::ios::binary | std::ios::trunc);
    bool ok = out.is_open();
    if (ok) {
      out.write(payload.data(), static_cast<std::streamsize>(payload.size()));
      out.flush();
      ok = static_cast<bool>(out);
    }
    self->recordCommandAuditAsync(sid, src_log, cmd_id, "export", ext, "/export", ok,
                                  ok ? "Session log exported" : "Failed to write exported session log");
    self->postUi([self, ok]() {
      self->showSidebarToast(
          ok ? std::wstring(self->tr(L"已导出会话日志", L"Session log exported"))
             : std::wstring(self->tr(L"写入导出文件失败", L"Failed to write exported session log")),
          ok ? ToastTone::Success : ToastTone::Warning);
    }, el::PostScope::Recompose);
  });
}

}  // namespace dsh::ui
