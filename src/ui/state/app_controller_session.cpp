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

namespace {

// 会话切换时自动取消进行中的语音录音，并通知朗读服务停止旧会话朗读
void stopVoiceAndReadAloudForSessionChange(plugin::PluginManager* mgr, std::string_view next_session_id) {
  if (!mgr) return;
  if (auto vsvc = mgr->services().get<plugin::VoiceInputService>(); vsvc && vsvc->isRecording()) {
    vsvc->cancelRecording();
  }
  if (auto rsvc = mgr->services().get<plugin::ReadAloudService>()) {
    rsvc->onSessionChanged(next_session_id);
  }
}

}  // namespace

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
  auto self = shared_from_this();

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
    auto ws_snap = self->workspace_store_->load();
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

void AppController::selectSession(const std::string& session_id) {
  // 点击当前已选中的会话时直接切回对话页，避免重复重放引起界面闪烁
  if (session_id == active_session_id_ && active_page_ == MainPage::Chat &&
      !loading_active_session_ && active_session_load_error_.empty()) {
    if (conversation_tab_ != ConversationTab::Chat) {
      conversation_tab_ = ConversationTab::Chat;
      offloadTrajectoryRowsAsync();
      notifyUiChanged();
    }
    return;
  }

  auto it = std::find_if(sessions_.begin(), sessions_.end(),
                         [&](const SessionListRow& r) { return r.id == session_id; });
  if (it == sessions_.end() && session_mgr_) {
    // 支持点击刚由当前运行期派生的子代理会话动态登记并打开只读记录
    if (auto hdr = session_mgr_->findKnownHeader(session_id)) {
      SessionListRow dyn;
      dyn.id = hdr->id;
      dyn.title = utf::utf8ToWide(hdr->id);
      dyn.cwd = hdr->cwd.value_or(utf::wideToUtf8(active_workspace_w_));
      dyn.agent_preset = hdr->agent_preset.value_or("");
      dyn.origin = hdr->origin.value_or(std::string{});
      dyn.parent_session_id = hdr->parent_session.value_or(std::string{});
      dyn.is_seeded = hdr->is_seeded;
      dyn.log_path = compat::generationLogPath(dsh_home_ / "sessions", hdr->cwd, hdr->id, 4);
      dyn.created_ms = hdr->created_at_ms;
      dyn.modified_ms = hdr->created_at_ms;
      // 动态打开的子会话没有侧栏标题：用共享 catalog 的 role/name，多级祖先面包屑才显示可读名称。
      if (const auto* ce = subagent_catalog_store_.findEntryByChild(session_id)) {
        if (!ce->label.empty()) dyn.title = ce->label;
        else if (!ce->name.empty()) dyn.title = ce->name;
      }
      sessions_.push_back(std::move(dyn));
      sessions_.back().running_subagents = subagent_catalog_store_.runningCount(session_id);
      bumpSidebarSearchRev();
      it = sessions_.end() - 1;
    }
  }
  if (it == sessions_.end()) return;

  // 已归档会话点击时拦截打开，提示用户先取消归档
  if (it->archived) {
    showSidebarToast(
        std::wstring(tr(L"已归档对话暂时无法查看，请取消归档后查看",
                        L"Archived sessions cannot be viewed until unarchived")),
        ToastTone::Warning);
    return;
  }

  // 切换到需读盘的会话时，先在同一后台任务释放大型闲置 Agent，降低新旧会话重叠峰值。
  ++navigation_intent_seq_;
  const auto leaving = active_session_id_ != session_id && !isSessionActivelyExecuting(active_session_id_)
                           ? active_session_id_ : std::string{};
  cacheCurrentSessionTailSnapshot();
  saveCurrentSessionDraft();
  // 离开运行中会话时关闭其增量前缀快径，后续切回直接走全量尾窗对齐，免去无效增量计算与二次重载
  if (!active_session_id_.empty() && active_session_id_ != session_id) {
    scheduleIdleSessionRelease(active_session_id_);
    if (auto prev_run = findRunState(active_session_id_)) {
      std::scoped_lock rlk(prev_run->mu);
      prev_run->use_incremental_tail = false;
    }
  }
  const bool prev_active_blank = isActiveSessionBlank();
  const bool next_active_blank = it->blank;
  setSessionUnread(it->id, false);
  it->failed = false;
  active_page_ = MainPage::Chat;
  conversation_tab_ = ConversationTab::Chat;
  session_panel_overlay_open_ = false;
  active_session_id_ = it->id;
  if (prev_active_blank || next_active_blank) {
    rebuildWorkspaceGroups(known_workspaces_);
  }
  stopVoiceAndReadAloudForSessionChange(plugin_mgr_.get(), active_session_id_);
  publishHostEvent("active_session_changed", buildActiveSessionJson());
  syncCuaPipWindow();
  if (reveal_session_id_ != active_session_id_) reveal_session_id_.clear();
  if (reveal_flash_session_id_ != active_session_id_) {
    reveal_flash_session_id_.clear();
    reveal_flash_start_ms_ = -1.0;
  }
  active_log_path_ = it->log_path;
  active_session_title_ = it->title;
  active_session_origin_ = it->origin;
  active_session_recorded_preset_ =
      it->agent_preset.empty() ? std::nullopt : std::optional<std::string>(it->agent_preset);
  active_session_preset_id_ = it->agent_preset.empty() ? defaultAgentPreset() : it->agent_preset;
  // 加载未完成前保守置 false，待真实日志投影完成后再显露输入框模式选择器，消除切会话闪烁
  active_session_preset_selectable_ = false;
  active_side_conversation_ids_.clear();
  staged_permission_mode_.reset();
  staged_model_selection_.reset();
  if (auto mit = pending_session_model_overrides_.find(active_session_id_);
      mit != pending_session_model_overrides_.end()) {
    active_session_model_selection_ = mit->second;
  } else if (session_mgr_) {
    if (auto live = session_mgr_->findLiveSession(active_session_id_)) {
      auto lsel = live->options().selection;
      if (!lsel.provider.empty() && !lsel.model.empty()) active_session_model_selection_ = std::move(lsel);
      else active_session_model_selection_.reset();
    } else {
      active_session_model_selection_.reset();
    }
  } else {
    active_session_model_selection_.reset();
  }
  rebuildModelAndEffortOptions();
  if (auto pit = pending_session_permission_overrides_.find(active_session_id_);
      pit != pending_session_permission_overrides_.end()) {
    active_session_permission_mode_ = pit->second;
  } else if (session_mgr_) {
    if (auto live = session_mgr_->findLiveSession(active_session_id_)) {
      active_session_permission_mode_ = live->permissionPreset();
    } else {
      active_session_permission_mode_.clear();
    }
  } else {
    active_session_permission_mode_.clear();
  }
  restoreSessionDraft(active_session_id_);
  // 自动展开所属工作区及其在工作区树中的祖先目录（优先匹配实际包含当前会话的分组）
  std::string ws_key;
  for (const auto& g : workspace_groups_) {
    const bool has_cur = std::any_of(g.session_indices.begin(), g.session_indices.end(),
                                     [&](size_t idx) { return sessions_[idx].id == active_session_id_; });
    if (has_cur) {
      ws_key = g.key;
      break;
    }
  }
  if (ws_key.empty()) {
    ws_key = it->cwd.empty() ? "__ungrouped__" : normalizeWorkspacePathKey(it->cwd);
  }
  bool expanded_changed = false;
  std::string cur_key = ws_key;
  while (!cur_key.empty()) {
    std::string next_parent;
    for (auto& g : workspace_groups_) {
      if (g.key == cur_key) {
        if (!g.expanded) {
          g.expanded = true;
          config_.workspace_expanded[g.key] = true;
          expanded_changed = true;
        }
        next_parent = g.parent_key;
        break;
      }
    }
    cur_key = next_parent;
  }
  if (expanded_changed) persistConfigAsync();
  const std::wstring next_ws_w = !it->cwd.empty() ? utf::utf8ToWide(it->cwd) : active_workspace_w_;
  dock_state_.switchSession(active_session_id_, next_ws_w);
  staged_preset_id_.reset();
  staged_preset_introduce_ = false;
  staged_team_mode_.reset();
  pending_team_disable_session_id_.reset();
  active_team_projection_ = {};
  if (!it->cwd.empty()) {
    const std::string prev_ws_key = normalizeWorkspacePathKey(utf::wideToUtf8(active_workspace_w_));
    const std::string next_ws_key = normalizeWorkspacePathKey(it->cwd);
    active_workspace_w_ = utf::utf8ToWide(it->cwd);
    resolveActiveWorld();
    if (prev_ws_key != next_ws_key) {
      refreshWorkspaceFiles();
    }
  } else {
    resolveActiveWorld();
  }
  if (world_) {
    for (const auto& rpath : dock_state_.takePendingAsyncRestoreFiles()) {
      const auto* ft = dock_state_.findOpenFile(rpath);
      if (!ft) continue;
      if (ft->is_remote && !world_->isRemote()) continue;
      reloadOpenFileInDock(rpath);
    }
  }
  session_stats_ = {};
  context_meter_ = {};
  active_turn_start_ms_ = 0;
  active_continuable_error_seq_ = 0;
  queued_prompts_.clear();
  auto target_run = findRunState(session_id);
  if (target_run) {
    std::scoped_lock rlk(target_run->mu);
    target_run->use_incremental_tail = false;
  }
  auto live = findLiveAgentFor(session_id);
  if (auto pit = pending_session_plan_overrides_.find(session_id);
      pit != pending_session_plan_overrides_.end()) {
    plan_mode_ = pit->second && isPlanModeAllowed();
  } else if (live) {
    plan_mode_ = live->planMode() && isPlanModeAllowed();
  } else {
    plan_mode_ = false;
  }
  queued_prompts_ = snapshotSessionInbox(session_id);
  if (!isPlanModeAllowed()) plan_mode_ = false;
  last_esc_stop_ms_ = 0;  // 切换会话时重置双击 Esc 停止计时
  streaming_text_.clear();
  streaming_reasoning_.clear();
  viewport_stream_epoch_ = 0;
  viewport_synced_text_bytes_ = 0;
  viewport_synced_reasoning_bytes_ = 0;
  live_reasoning_open_ = false;
  active_session_load_error_.clear();
  clearFocusedChatNode();
  loading_active_session_ = true;
  session_load_skeleton_visible_ = false;
  active_history_window_turns_ = kDefaultHistoryWindowTurns;
  active_unloaded_turn_count_ = 0;
  active_loaded_from_turn_ = 1;
  loading_older_turns_ = false;
  refreshSubagentLineageAsync(session_id);

  const uint64_t load_epoch = nextProjectionEpoch();
  applied_projection_epoch_ = load_epoch;
  bindLiveBackgroundSessionIfActive(session_id);
  if (session_mgr_) {
    // 异步在后台线程池执行闲置淘汰，避免 UI 主线程同步析构大实例或调用 _heapmin()
    pool_.post([mgr = session_mgr_]() { mgr->evictIdleSessions(); });
  }

  const auto path = it->log_path;
  const std::string ws_utf8 = utf::wideToUtf8(active_workspace_w_);
  const bool live_now = isSessionActivelyExecuting(session_id);

  // 预分配 ID 的全新会话尚未完成磁盘建档时直接渲染内存首轮提问气泡，避免秒切回误报文件不存在
  if (target_run) {
    std::wstring init_prompt;
    std::vector<std::wstring> init_atts;
    int64_t init_start_ms = 0;
    {
      std::scoped_lock rlk(target_run->mu);
      if (target_run->running && !target_run->pending_initial_prompt.empty()) {
        init_prompt = target_run->pending_initial_prompt;
        init_atts = target_run->pending_initial_attachments;
        init_start_ms = target_run->started_at_ms;
      }
    }
    std::error_code ec;
    if (!init_prompt.empty() && (path.empty() || !std::filesystem::exists(compat::toNativeLongPath(path), ec))) {
      offloadActiveSessionBuffersAsync();
      loading_active_session_ = false;
      session_load_skeleton_visible_ = false;
      last_switch_was_instant_ = true;
      active_turn_start_ms_ = init_start_ms > 0 ? init_start_ms : nowEpochMs();
      ChatDisplayItem user_item;
      user_item.stable_id = static_cast<uint64_t>(active_turn_start_ms_);
      user_item.turn = 1;
      user_item.kind = ChatDisplayItem::Kind::User;
      user_item.title = std::wstring(tr(L"用户", L"User"));
      user_item.body = init_prompt;
      for (const auto& p : init_atts) {
        UserAttachmentItem ua;
        const std::filesystem::path fp(p);
        ua.type = isSupportedVisionImagePath(p) ? UserAttachmentItem::Type::Image : UserAttachmentItem::Type::File;
        ua.file_name = fp.filename().wstring();
        if (ua.type == UserAttachmentItem::Type::Image) {
          fillImageDimensionsFromPath(fp, ua.image_width, ua.image_height);
        }
        user_item.attachments.push_back(std::move(ua));
      }
      active_items_.push_back(std::move(user_item));
      TurnNavItem nav;
      nav.turn = 1;
      nav.prompt = utf::utf8ToWide(collapsePreviewUtf8(utf::wideToUtf8(init_prompt), 50));
      nav.anchor_item_index = 0;
      nav.loaded = true;
      active_turn_nav_.push_back(std::move(nav));
      ++session_switch_seq_;
      ++chat_view_generation_;
      syncActiveViewportFromRun(target_run);
      notifyUiChanged();
      return;
    }
  }

  // 热缓存命中快径：非运行中会话且磁盘 size/mtime 与展示偏好均未变时，毫秒级同步切换上屏
  if (!live_now) {
    if (auto cached = lookupCachedTailView(session_id, path)) {
      offloadActiveSessionBuffersAsync();
      loading_active_session_ = false;
      session_load_skeleton_visible_ = false;
      last_switch_was_instant_ = true;
      active_session_index_ = std::move(cached->index);
      const std::wstring extracted_title = cached->view.title;
      if (!extracted_title.empty() && extracted_title != L"Untitled Session" && extracted_title != L"新会话") {
        active_session_title_ = extracted_title;
      }
      ++session_switch_seq_;
      applyProjectedSessionView(std::move(cached->view), load_epoch);
      notifyUiChanged();
      return;
    }
  }

  last_switch_was_instant_ = false;
  active_session_index_.reset();
  // 仅当旧会话本身极其庞大时立即异步卸载，避免切会话期两份超大视图双峰叠堆；普通会话保留 140ms 防闪烁
  if (active_items_.size() > 1500) {
    offloadActiveSessionBuffersAsync();
    ++chat_view_generation_;
  }
  notifyUiChanged();

  auto self = shared_from_this();

  // 延迟 140ms 阈值：普通会话在阈值内完成加载时不闪出骨架屏；超大历史加载超时后再卸载旧内容并平滑淡入骨架屏
  el::postDelayed(0.140, [self, sid = session_id, load_epoch]() {
    if (!self->ui_alive_->load(std::memory_order_acquire)) return;
    if (!self->loading_active_session_ || self->active_session_id_ != sid ||
        self->projection_epoch_.load(std::memory_order_acquire) != load_epoch) {
      return;
    }
    self->offloadActiveSessionBuffersAsync();
    ++self->chat_view_generation_;
    self->session_load_skeleton_visible_ = true;
    self->notifyUiChanged();
  });

  const int initial_window = active_history_window_turns_;
  const auto load_t0 = std::chrono::steady_clock::now();
  pool_.post([self, path, sid = session_id, ws_utf8, live_now, load_epoch, initial_window, load_t0, leaving]() mutable {
    if (!leaving.empty() && self->session_mgr_ && self->projection_epoch_.load() == load_epoch)
      self->session_mgr_->releaseLargeIdleSession(leaving);
    auto res = self->projectSessionLogFileIndexed(path, sid, ws_utf8, live_now, load_epoch, false, initial_window);
    if (!res) {
      if (res.error().code == "SESSION_LOAD_SUPERSEDED") return;
      const auto msg = utf::utf8ToWide("加载失败 [" + res.error().code + "]: " + res.error().message);
      self->postUi([self, sid, load_epoch, msg]() {
        if (self->active_session_id_ == sid &&
            self->projection_epoch_.load(std::memory_order_acquire) == load_epoch) {
          self->offloadActiveSessionBuffersAsync();
          self->loading_active_session_ = false;
          self->session_load_skeleton_visible_ = false;
          self->active_session_load_error_ = msg;
          ++self->session_switch_seq_;
          ++self->chat_view_generation_;
        }
        self->showSidebarToast(msg, ToastTone::Warning);
      }, el::PostScope::Recompose);
      return;
    }

    auto loaded = std::move(res.value());
    const double elapsed_ms =
        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - load_t0).count();

    self->postUi([self, sid, load_epoch, elapsed_ms, loaded = std::move(loaded)]() mutable {
      if (self->active_session_id_ != sid ||
          self->projection_epoch_.load(std::memory_order_acquire) != load_epoch) {
        return;
      }
      self->offloadActiveSessionBuffersAsync();
      self->loading_active_session_ = false;
      self->session_load_skeleton_visible_ = false;
      self->last_switch_was_instant_ = (elapsed_ms < 60.0);
      self->active_session_index_ = std::move(loaded.index);
      const std::wstring extracted_title = loaded.view.title;
      if (!extracted_title.empty() && extracted_title != L"Untitled Session" && extracted_title != L"新会话") {
        self->active_session_title_ = extracted_title;
      }
      ++self->session_switch_seq_;
      self->applyProjectedSessionView(std::move(loaded.view), load_epoch);
      // 节流温裁剪冷文本布局与高亮缓存（每 4 次冷切执行一次），避免来回切会话频繁清空热缓存
      if ((++self->session_switch_trim_counter_ % 4u) == 0u) {
        el::trimWindowCaches(false);
      }
      if (auto live_run = self->findRunState(sid)) {
        bool still_running = false;
        {
          std::scoped_lock rlk(live_run->mu);
          still_running = live_run->running;
        }
        if (still_running) {
          self->syncActiveViewportFromRun(live_run);
        }
      }
      bool blank_state_changed = false;
      const bool detected_blank = (self->active_turn_count_ == 0 && !self->isSessionRunningLive(sid));
      for (auto& r : self->sessions_) {
        if (r.id == sid) {
          if (!extracted_title.empty() && extracted_title != L"Untitled Session" && extracted_title != L"新会话") {
            if (r.title != extracted_title) self->bumpSidebarSearchRev();
            r.title = extracted_title;
            r.title_hydrated = true;
          }
          if (r.blank != detected_blank) {
            r.blank = detected_blank;
            if (r.blank && r.unread) self->setSessionUnread(r.id, false);
            self->bumpSidebarSearchRev();
            blank_state_changed = true;
          }
          break;
        }
      }
      if (blank_state_changed) {
        self->rebuildWorkspaceGroups(self->known_workspaces_);
      }
    }, el::PostScope::Recompose);
  });
}

void AppController::createNewSession() {
  scheduleIdleSessionRelease(active_session_id_);
  ++navigation_intent_seq_;
  cacheCurrentSessionTailSnapshot();
  saveCurrentSessionDraft();
  if (!active_session_id_.empty()) {
    if (auto prev_run = findRunState(active_session_id_)) {
      std::scoped_lock rlk(prev_run->mu);
      prev_run->use_incremental_tail = false;
    }
  }
  const bool prev_active_blank = isActiveSessionBlank();
  active_page_ = MainPage::Chat;
  conversation_tab_ = ConversationTab::Chat;
  active_session_id_.clear();
  if (prev_active_blank) {
    rebuildWorkspaceGroups(known_workspaces_);
  }
  stopVoiceAndReadAloudForSessionChange(plugin_mgr_.get(), active_session_id_);
  publishHostEvent("active_session_changed", buildActiveSessionJson());
  syncCuaPipWindow();
  active_session_index_.reset();
  active_plugin_records_.clear();
  active_feedback_by_msg_id_.clear();
  active_compaction_shadows_.clear();
  active_max_human_turn_ = 0;
  last_switch_was_instant_ = true;
  reveal_session_id_.clear();
  reveal_flash_session_id_.clear();
  reveal_flash_start_ms_ = -1.0;
  active_log_path_.clear();
  send_error_notices_.erase(std::string{});
  restoreSessionDraft({});
  plan_mode_ = false;
  ++session_switch_seq_;
  dock_state_.resetToNewDraftSession();
  staged_preset_id_.reset();
  staged_preset_introduce_ = false;
  staged_team_mode_.reset();
  staged_permission_mode_.reset();
  staged_model_selection_.reset();
  active_session_model_selection_.reset();
  active_session_permission_mode_.clear();
  rebuildModelAndEffortOptions();
  pending_team_disable_session_id_.reset();
  active_session_origin_.clear();
  active_session_recorded_preset_.reset();
  active_session_preset_selectable_ = true;
  active_side_conversation_ids_.clear();
  active_session_preset_id_ = defaultAgentPreset();
  resolveActiveWorld();
  if (session_mgr_) {
    // 异步在后台线程池执行闲置淘汰，避免 UI 主线程同步析构大实例或调用 _heapmin()
    pool_.post([mgr = session_mgr_]() { mgr->evictIdleSessions(); });
  }
  offloadActiveSessionBuffersAsync();
  queued_prompts_.clear();
  active_turn_start_ms_ = 0;
  active_continuable_error_seq_ = 0;
  applied_projection_epoch_ = nextProjectionEpoch();
  clearFocusedChatNode();
  active_subagent_lineage_ = SubagentLineageView{};
  active_team_projection_ = {};
  active_team_projection_.enabled = defaultTeamModeEnabled();
  el::trimWindowCaches(false);
  ++chat_view_generation_;
  active_turn_count_ = 0;
  active_step_count_ = 0;
  active_history_window_turns_ = kDefaultHistoryWindowTurns;
  active_unloaded_turn_count_ = 0;
  active_loaded_from_turn_ = 1;
  loading_older_turns_ = false;
  total_session_tokens_ = 0;
  cache_hit_percent_ = 0;
  session_duration_ms_ = 0;
  streaming_text_.clear();
  streaming_reasoning_.clear();
  viewport_stream_epoch_ = 0;
  viewport_synced_text_bytes_ = 0;
  viewport_synced_reasoning_bytes_ = 0;
  loading_active_session_ = false;
  session_load_skeleton_visible_ = false;
  last_esc_stop_ms_ = 0;  // 新建会话时重置双击 Esc 停止计时
  last_turn_stats_ = {};
  session_stats_ = {};
  context_meter_ = {};
  dock_focused_ = false;
  const auto cur_sel = activeModelSelection();
  if (auto mdef = providers_->findModelDefinition(cur_sel.provider, cur_sel.model)) {
    if (mdef->context_window > 0) context_meter_.context_window = mdef->context_window;
  }
  active_session_title_ = L"新会话";
  notifyUiChanged();
}

void AppController::createNewSessionInWorkspace(const std::string& workspace_path) {
  if (!workspace_path.empty()) {
    setWorkspaceGroupExpanded(normalizeWorkspacePathKey(workspace_path), true);
    switchActiveWorkspace(workspace_path);
  }
  createNewSession();
}

bool AppController::canForkSession(const SessionListRow& row) const noexcept {
  if (update_install_locked_ || row.id.empty()) return false;
  if (row.id == active_session_id_ && (isActiveSessionBlank() || active_log_path_.empty())) return false;
  return !row.blank && !row.archived && !row.log_path.empty();
}

bool AppController::canForkSession(std::string_view session_id) const noexcept {
  if (update_install_locked_ || session_id.empty()) return false;
  if (session_id == active_session_id_) {
    if (isActiveSessionBlank() || active_log_path_.empty()) return false;
  }
  for (const auto& r : sessions_) {
    if (r.id == session_id) {
      return !r.blank && !r.archived && !r.log_path.empty();
    }
  }
  const auto& archived = workspace_snapshot_.archived_session_ids;
  if (std::find(archived.begin(), archived.end(), session_id) != archived.end()) return false;
  if (session_id == active_session_id_) return !active_log_path_.empty();
  return session_mgr_ && session_mgr_->findKnownLogPath(session_id).has_value();
}

std::optional<AppController::ForkSourceInfo> AppController::resolveForkSource(
    const std::string& session_id) const {
  if (session_id.empty()) return std::nullopt;
  for (const auto& r : sessions_) {
    if (r.id == session_id) {
      if (r.log_path.empty()) return std::nullopt;
      const std::wstring title =
          (session_id == active_session_id_ && !active_session_title_.empty()) ? active_session_title_ : r.title;
      return ForkSourceInfo{r.id, r.log_path, title};
    }
  }
  if (session_id == active_session_id_ && !active_log_path_.empty()) {
    return ForkSourceInfo{active_session_id_, active_log_path_, active_session_title_};
  }
  if (session_mgr_) {
    if (auto lp = session_mgr_->findKnownLogPath(session_id); lp.has_value()) {
      return ForkSourceInfo{session_id, *lp, {}};
    }
  }
  return std::nullopt;
}

std::unordered_set<std::wstring> AppController::collectTakenSessionTitles() const {
  std::unordered_set<std::wstring> taken;
  taken.reserve(sessions_.size() + 2);
  for (const auto& r : sessions_) {
    if (!r.archived && !compat::isHiddenChildOrigin(r.origin) && !r.title.empty()) {
      taken.insert(r.title);
    }
  }
  if (!active_session_title_.empty()) {
    taken.insert(active_session_title_);
  }
  return taken;
}

void AppController::syncForkedSessionSummary(const SessionListRow& row) const {
  if (!session_mgr_) return;
  compat::SessionSummary sum;
  sum.header.version = compat::kSessionFormatVersion;
  sum.header.id = row.id;
  sum.header.created_at_ms = row.created_ms;
  if (!row.cwd.empty()) sum.header.cwd = row.cwd;
  if (!row.agent_preset.empty()) sum.header.agent_preset = row.agent_preset;
  if (!row.parent_session_id.empty()) sum.header.parent_session = row.parent_session_id;
  if (!row.origin.empty()) sum.header.origin = row.origin;
  sum.header.is_seeded = row.is_seeded;
  sum.log_path = row.log_path;
  sum.physical_version = compat::kSessionFormatVersion;
  sum.modified_ms = row.modified_ms;
  sum.title = utf::wideToUtf8(row.title);
  session_mgr_->upsertSummary(std::move(sum));
}

void AppController::forkActiveSession() {
  if (!active_session_id_.empty()) forkSessionById(active_session_id_);
}

void AppController::forkSessionById(const std::string& session_id) {
  if (!canForkSession(session_id)) return;
  auto src = resolveForkSource(session_id);
  if (!src.has_value()) return;
  forkSessionFromLog(std::move(*src), ForkCutMode::LatestCompletedTurn, 0);
}

void AppController::forkSessionAtSeq(uint64_t end_seq) {
  forkSessionAtSeqFor(active_session_id_, end_seq);
}

// 按指定会话与轮末 end_seq 精确截断创建新分支会话
void AppController::forkSessionAtSeqFor(const std::string& session_id, uint64_t end_seq) {
  if (!canForkSession(session_id)) {
    showSidebarToast(std::wstring(tr(L"当前会话尚无已完成轮次可分支", L"No completed turn available to branch from")),
                     ToastTone::Neutral);
    return;
  }
  auto src = resolveForkSource(session_id);
  if (!src.has_value()) {
    showSidebarToast(std::wstring(tr(L"当前会话尚无已完成轮次可分支", L"No completed turn available to branch from")),
                     ToastTone::Neutral);
    return;
  }
  forkSessionFromLog(std::move(*src), ForkCutMode::ExactSeq, end_seq);
}

void AppController::syncLiveParentBeforeFork(ForkSessionDiskRequest& req) const {
  if (!session_mgr_ || req.parent_id.empty()) return;
  auto live = session_mgr_->findLiveSession(req.parent_id);
  if (!live) return;
  // 通过活跃 AgentLoop 的 write_mu_ 同步等待已接受写入完成刷盘，并锁定一致的前缀上界与当前日志代际路径
  req.max_persisted_count = live->nextSeq();
  if (const auto& lp = live->logPath(); !lp.empty()) {
    req.src_log_path = lp;
  }
}

void AppController::forkSessionFromLog(ForkSourceInfo src, ForkCutMode cut_mode, uint64_t target_seq) {
  bool expected = false;
  if (!fork_in_flight_->compare_exchange_strong(expected, true, std::memory_order_acq_rel)) return;
  // RAII 单飞守卫：无论后台成功、报错、抛异常还是提前销毁，析构时必然复位 fork_in_flight_
  auto in_flight_guard = std::shared_ptr<void>(nullptr, [flag = fork_in_flight_](void*) {
    flag->store(false, std::memory_order_release);
  });

  ForkSessionDiskRequest req;
  req.parent_id = src.id;
  req.src_log_path = std::move(src.log_path);
  req.base_title = std::move(src.base_title);
  req.cut_mode = cut_mode;
  req.target_seq = target_seq;
  req.taken_titles = collectTakenSessionTitles();

  const uint64_t origin_nav_seq = navigation_intent_seq_;
  const MainPage origin_page = active_page_;

  auto self = shared_from_this();
  pool_.post([self,
              req = std::move(req),
              origin_nav_seq,
              origin_page,
              in_flight_guard = std::move(in_flight_guard)]() mutable {
    req.english = self->liveProjectionPrefs().english;
    self->syncLiveParentBeforeFork(req);
    auto res = createForkedSessionOnDisk(*self->session_store_, req);
    if (!res) {
      const bool direct_msg =
          (res.error().code == "EMPTY_SOURCE_SESSION" || res.error().code == "NO_COMPLETED_TURN" ||
           res.error().code == "FORK_TARGET_NOT_FOUND");
      const std::string err_utf8 =
          direct_msg ? res.error().message
                     : ((req.english ? "Failed to branch conversation: " : "分叉会话失败: ") + res.error().message);
      const auto err = utf::utf8ToWide(err_utf8);
      self->postUi([self, err, in_flight_guard = std::move(in_flight_guard)]() mutable {
        in_flight_guard.reset();
        self->showSidebarToast(err, ToastTone::Warning);
      }, el::PostScope::Recompose);
      return;
    }

    // 分叉落盘后即时同步元数据至 SessionManager 索引，免去后续冷查定位
    self->syncForkedSessionSummary(res.value().row);

    self->postUi([self,
                  parent_id = std::move(req.parent_id),
                  origin_nav_seq,
                  origin_page,
                  forked = std::move(res.value()),
                  in_flight_guard = std::move(in_flight_guard)]() mutable {
      in_flight_guard.reset();
      const std::string forked_id = forked.row.id;
      const std::string forked_cwd = forked.row.cwd;
      const std::wstring forked_title = forked.row.title;
      // 若源会话为隐藏子会话（subagent / side），沿父链追溯到可见根会话，确保分支归属同一工作区并紧邻插入
      std::string anchor_parent_id = parent_id;
      std::string attach_cwd = forked_cwd;
      for (int depth = 0; depth < 16 && !anchor_parent_id.empty(); ++depth) {
        auto pit = std::find_if(self->sessions_.begin(), self->sessions_.end(),
                                [&](const SessionListRow& r) { return r.id == anchor_parent_id; });
        if (pit == self->sessions_.end()) break;
        if (!compat::isHiddenChildOrigin(pit->origin)) {
          // 若子代理在 worktree 等派生目录导致自身 cwd 未命中已登记工作区，则附着到根会话所属工作区
          if (!pit->cwd.empty()) {
            const std::string fkey = normalizeWorkspacePathKey(attach_cwd);
            const bool direct_hit =
                !fkey.empty() &&
                std::any_of(self->known_workspaces_.begin(), self->known_workspaces_.end(),
                            [&](const compat::WorkspaceRecord& rec) {
                              return normalizeWorkspacePathKey(rec.path) == fkey;
                            });
            if (!direct_hit) attach_cwd = pit->cwd;
          }
          break;
        }
        if (pit->parent_session_id.empty()) break;
        anchor_parent_id = pit->parent_session_id;
      }
      self->upsertSessionRow(std::move(forked.row), true);
      self->attachSessionToWorkspace(forked_id, attach_cwd, anchor_parent_id);
      self->placeForkedSessionInManualOrders(forked_id, anchor_parent_id);
      self->workspace_initial_scan_done_ = true;
      self->rebuildWorkspaceGroups(self->known_workspaces_);

      // 仅当后台拷贝期间未发生任何新的同步导航切换时，统一委托 selectSession 切入新分支
      if (self->navigation_intent_seq_ == origin_nav_seq && self->active_page_ == origin_page) {
        self->selectSession(forked_id);
        self->showSidebarToast(
            std::wstring(self->tr(L"已在新对话中创建分支", L"Branched into a new conversation")),
            ToastTone::Success);
      } else {
        const std::wstring tip =
            self->isEnglish()
                ? (L"Branched conversation created: " + forked_title)
                : (L"已创建分支会话「" + forked_title + L"」");
        self->showSidebarToast(tip, ToastTone::Success);
      }
    }, el::PostScope::Recompose);
  });
}

void AppController::inspectToolCallInTrajectory(const std::string& call_id, uint64_t fallback_seq) {
  focused_trajectory_call_id_ = call_id;
  focused_trajectory_seq_ = fallback_seq;
  ++trajectory_focus_rev_;
  conversation_tab_ = ConversationTab::Trajectory;
  loadActiveTrajectoryAsync();
  notifyUiChanged();
}

void AppController::openCompactionInDock(const ChatDisplayItem& item) {
  CompactionPreviewTab tab;
  // 按会话前缀隔离压缩摘要页签键，防止跨会话 seq 冲突互相覆盖
  tab.tab_key = utf::utf8ToWide(active_session_id_) + L":compact-" + std::to_wstring(item.seq);
  tab.title = item.title;
  tab.summary_markdown = utf::utf8ToWide(item.compaction_summary_utf8);
  tab.shadowed_event_count = item.shadowed_event_count;
  tab.shadowed_tokens = item.shadowed_tokens;
  tab.manual = item.manual_compaction;

  active_page_ = MainPage::Chat;
  dock_state_.setExpanded(true);
  dock_focused_ = true;
  dock_state_.openCompactionPreviewTab(std::move(tab));
  notifyUiChanged();
}

void AppController::openPlanInDock(std::wstring title, std::wstring markdown) {
  CompactionPreviewTab tab;
  tab.tab_key = utf::utf8ToWide(active_session_id_) + L":plan-preview";
  tab.title = title.empty() ? std::wstring(tr(L"实施方案", L"Implementation Plan")) : std::move(title);
  tab.summary_markdown = std::move(markdown);
  tab.manual = false;

  active_page_ = MainPage::Chat;
  dock_state_.setExpanded(true);
  dock_focused_ = true;
  dock_state_.openCompactionPreviewTab(std::move(tab));
  notifyUiChanged();
}

void AppController::openSkillInDock(std::wstring_view skill_name) {
  if (skill_name.empty()) return;
  const std::string target = utf::wideToUtf8(skill_name);
  std::optional<std::filesystem::path> ws_opt;
  if (!active_workspace_w_.empty() && active_workspace_w_.find(L"://") == std::wstring::npos) {
    std::error_code ec;
    std::filesystem::path wp(active_workspace_w_);
    if (std::filesystem::exists(wp, ec)) ws_opt = std::move(wp);
  }
  for (const auto& sk : compat::discoverSkills(dsh_home_, ws_opt)) {
    if (sk.name == target && !sk.skill_md_path.empty()) {
      openWorkspaceFileInDock(sk.skill_md_path.wstring());
      return;
    }
  }
  showSidebarToast(std::wstring(tr(L"未找到技能定义文件：", L"Skill definition not found: ")) + std::wstring(skill_name),
                   ToastTone::Warning);
}

void AppController::openTurnDiffInDock(int turn, const std::vector<ChangedFileEntry>& files, size_t initial_idx) {
  if (files.empty()) return;
  TurnDiffReviewTab tab;
  // 按会话前缀隔离轮次变更审查页签键，防止跨会话 turn 号冲突
  tab.tab_key = utf::utf8ToWide(active_session_id_) + L":diff-turn-" + std::to_wstring(turn);
  tab.turn = turn;
  tab.selected_file_idx = std::min(initial_idx, files.size() - 1);
  tab.side_by_side = true;
  tab.files = files;

  active_page_ = MainPage::Chat;
  dock_state_.setExpanded(true);
  dock_focused_ = true;
  dock_state_.openTurnDiffReviewTab(std::move(tab));
  notifyUiChanged();
}

void AppController::selectTurnDiffFile(std::wstring_view content_id, size_t file_idx) {
  if (auto* mut = dock_state_.findTurnDiffReviewMut(content_id)) {
    if (file_idx < mut->files.size()) {
      mut->selected_file_idx = file_idx;
      notifyUiChanged();
    }
  }
}

void AppController::toggleTurnDiffSideBySide(std::wstring_view content_id) {
  if (auto* mut = dock_state_.findTurnDiffReviewMut(content_id)) {
    mut->side_by_side = !mut->side_by_side;
    notifyUiChanged();
  }
}

void AppController::toggleTurnDiffWordWrap(std::wstring_view content_id) {
  if (auto* mut = dock_state_.findTurnDiffReviewMut(content_id)) {
    mut->word_wrap = !mut->word_wrap;
    notifyUiChanged();
  }
}

std::wstring AppController::renameModalTargetTitle() const {
  if (!rename_target_session_id_.empty()) {
    for (const auto& r : sessions_) {
      if (r.id == rename_target_session_id_) return r.title.empty() ? active_session_title_ : r.title;
    }
  }
  return active_session_title_;
}

void AppController::setRenameModalOpen(bool open) {
  if (open && rename_target_session_id_.empty()) {
    rename_target_session_id_ = active_session_id_;
  } else if (!open) {
    rename_target_session_id_.clear();
  }
  rename_modal_open_ = open;
  notifyUiChanged();
}

void AppController::openRenameForSession(const std::string& session_id) {
  for (const auto& r : sessions_) {
    if (r.id == session_id && r.blank) return;
  }
  rename_target_session_id_ = session_id;
  rename_modal_open_ = true;
  notifyUiChanged();
}

void AppController::renameSessionDirect(const std::string& session_id, std::wstring new_title) {
  if (session_id.empty() || new_title.empty()) return;
  if (session_id == active_session_id_) {
    active_session_title_ = new_title;
  }
  std::filesystem::path log_path;
  for (auto& r : sessions_) {
    if (r.id == session_id) {
      if (r.blank) return;
      r.title = new_title;
      r.title_hydrated = true;
      log_path = r.log_path;
      bumpSidebarSearchRev();
      break;
    }
  }
  const std::string title_utf8 = utf::wideToUtf8(new_title);
  auto self = shared_from_this();
  pool_.submit([self, session_id, title_utf8, log_path]() {
    (void)self->workspace_store_->updateCachedSessionTitle(session_id, title_utf8);
    std::shared_ptr<agent::AgentLoop> live = self->findLiveAgentFor(session_id);
    if (live) {
      (void)live->updateSessionTitle(title_utf8, "user");
      return;
    }
    if (!log_path.empty()) {
      auto wh = self->session_store_->openForWrite(log_path);
      if (wh) {
        compat::SessionEvent tev;
        tev.seq = wh.value().nextSeq();
        tev.time_ms = nowEpochMs();
        tev.type = "session/title";
        tev.data = {{"title", title_utf8}, {"messageSeqs", nlohmann::json::array()}, {"source", {{"kind", "user"}}}};
        (void)wh.value().appendEvents({std::move(tev)});
        wh.value().close();
      }
    }
  });
  showSidebarToast(std::wstring(tr(L"会话标题已更新", L"Session renamed")), ToastTone::Success);
  notifyUiChanged();
}

void AppController::renameActiveSession(std::wstring new_title) {
  const std::string target_id = rename_target_session_id_.empty() ? active_session_id_ : rename_target_session_id_;
  rename_target_session_id_.clear();
  rename_modal_open_ = false;
  if (target_id.empty() || new_title.empty()) {
    notifyUiChanged();
    return;
  }
  renameSessionDirect(target_id, std::move(new_title));
}

bool AppController::canRetryLastTurn() const noexcept {
  if (isAgentRunning() || loading_active_session_ || active_session_id_.empty() ||
      active_log_path_.empty() || active_continuable_error_seq_ == 0 ||
      !queued_prompts_.empty() || hasLaterTurns()) {
    return false;
  }
  if (compat::isHiddenChildOrigin(active_session_origin_) || active_session_origin_ == "subagent") {
    return false;
  }
  return true;
}

void AppController::retryLastTurn() {
  if (!canRetryLastTurn()) return;
  dispatchContinuationTurn();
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
