// AppController 输入框斜杠命令、@ 引用自动补全、图像附件编码与排队插话管理
#include "ui/state/app_controller.h"

#include "agent/dynamic_skill_registry.h"
#include "agent/preset_registry.h"
#include "agent/session_manager.h"
#include "agent/surface.h"
#include "agent/tool.h"
#include "base/time_utils.h"
#include "base/utf.h"
#include "compat/attachments.h"
#include "compat/paths.h"
#include "compat/session_store.h"
#include "exec/runtime/job_manager.h"
#include "plugin/services/cua_service.h"
#include "plugin/services/forge_service.h"
#include "plugin/services/mcp_manager_service.h"
#include "plugin/services/session_ext_services.h"
#include "ui/state/session_log_ops.h"

#include <algorithm>
#include <cctype>
#include <cwctype>
#include <filesystem>
#include <fstream>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace dsh::ui {

namespace {

// 子会话自己的 subagent descriptor 之后的回合时间线：与 subagentTiming 投影保持同一事实来源。
struct SubagentChildTiming {
  bool descriptor_seen = false;
  bool has_active = false;
  int64_t active_since_ms = 0;
  int64_t settled_ms = 0;
  int64_t last_ended_ms = 0;
  bool last_completed = false;
  bool usage_seen = false;
  int64_t total_tokens = 0;
  std::string mode;
  std::wstring label;
};

SubagentChildTiming foldSubagentChildTiming(const std::vector<compat::SessionEvent>& events) {
  SubagentChildTiming out;
  int cur_turn = 0;
  int cur_step = 0;
  struct LastUsage { bool valid = false; int turn = 0; int step = 0; int64_t total = 0; } last_usage;
  for (const auto& ev : events) {
    if (ev.type == "subagent/descriptor" && ev.data.is_object()) {
      out.descriptor_seen = true;
      out.settled_ms = 0;
      out.last_ended_ms = 0;
      out.last_completed = false;
      if (ev.data.contains("mode") && ev.data["mode"].is_string()) out.mode = ev.data["mode"].get<std::string>();
      if (ev.data.contains("label") && ev.data["label"].is_string()) out.label = utf::utf8ToWide(ev.data["label"].get<std::string>());
      continue;
    }
    if (ev.type == "llm/retry-started" && ev.data.is_object()) {
      // 同一 turn/step 报过 usage 的失败尝试若被重试，不再由最终 message 扣减其成本。
      const int t = (ev.data.contains("turn") && ev.data["turn"].is_number_integer()) ? ev.data["turn"].get<int>() : cur_turn;
      const int s = (ev.data.contains("step") && ev.data["step"].is_number_integer()) ? ev.data["step"].get<int>() : cur_step;
      if (last_usage.valid && last_usage.turn == t && last_usage.step == s) last_usage.valid = false;
      continue;
    }
    if ((ev.type == "assistant/attempt" || ev.type == "assistant/message") && ev.data.is_object()) {
      // 与 session_projector 的 usage 账户同口径：同 turn/step 的 attempt 与最终 message 只保留最后一次。
      compat::AssistantLightSummary sum;
      const std::string raw = ev.data.dump();
      compat::SessionStore::extractAssistantLightSummary(raw, sum);
      const bool is_msg = ev.type == "assistant/message";
      if (is_msg && sum.has_turn) cur_turn = sum.turn;
      const int turn_num = is_msg ? cur_turn : (sum.has_turn ? sum.turn : cur_turn);
      if (is_msg && sum.has_step) cur_step = sum.step;
      const int step_num = sum.has_step ? sum.step : cur_step;
      if (sum.has_usage) {
        const int64_t in_t = std::max<int64_t>(0, sum.input_tokens);
        const int64_t out_t = std::max<int64_t>(0, sum.output_tokens);
        const int64_t cr_t = std::max<int64_t>(0, sum.cache_read_tokens);
        const int64_t cw_t = std::max<int64_t>(0, sum.cache_write_tokens);
        if (last_usage.valid && last_usage.turn == turn_num && last_usage.step == step_num) {
          out.total_tokens -= last_usage.total;
        }
        last_usage = {true, turn_num, step_num, in_t + out_t + cr_t + cw_t};
        out.total_tokens += last_usage.total;
        out.usage_seen = true;
      }
      continue;
    }
    if (ev.type == "turn/start" && ev.time_ms > 0) {
      // descriptor 之前的轮次属于 fork 种子/父会话，不参与子代理运行态与耗时。
      if (out.descriptor_seen) {
        out.has_active = true;
        out.active_since_ms = ev.time_ms;
        // 新回合开始即清除上一回合完成态；未结束前不得沿用 Done。
        out.last_completed = false;
        out.last_ended_ms = 0;
      }
    } else if (ev.type == "turn/end" && out.descriptor_seen && out.has_active) {
      out.settled_ms += std::max<int64_t>(0, ev.time_ms - out.active_since_ms);
      out.last_ended_ms = ev.time_ms;
      out.last_completed = ev.data.is_object() && ev.data.contains("reason") && ev.data["reason"].is_object() &&
                           ev.data["reason"].contains("kind") && ev.data["reason"]["kind"].is_string() &&
                           ev.data["reason"]["kind"].get<std::string>() == "completed";
      out.has_active = false;
    }
  }
  return out;
}

// 可在后台线程执行的目录构建：输入全部按值快照，只读取共享 SessionManager/会话日志。
std::vector<SubagentSpawnRecord> buildSubagentCatalog(
    std::vector<SubagentSpawnRecord> cache,
    const std::vector<SessionListRow>& sessions,
    const std::shared_ptr<agent::SessionManager>& session_mgr,
    const std::string& active_session_id) {
  std::unordered_map<std::string, size_t> row_index;
  for (size_t i = 0; i < cache.size(); ++i) {
    if (!cache[i].child_session_id.empty()) row_index[cache[i].child_session_id] = i;
  }
  if (session_mgr && !active_session_id.empty()) {
    for (const auto& ds : session_mgr->collectSubagentDescendants(active_session_id)) {
      const std::string id = ds.header.id;
      if (id.empty()) continue;
      const SessionListRow* row = nullptr;
      for (const auto& s : sessions) { if (s.id == id) { row = &s; break; } }
      const std::string parent = ds.header.parent_session.has_value() ? *ds.header.parent_session : std::string{};
      if (!parent.empty() && parent != active_session_id) {
        if (auto pit = row_index.find(parent); pit != row_index.end() && cache[pit->second].external) continue;
      }
      const SubagentChildTiming timing = foldSubagentChildTiming(session_mgr->readKnownSessionEvents(id));
      size_t idx = 0;
      if (auto it = row_index.find(id); it != row_index.end()) {
        idx = it->second;
      } else {
        idx = cache.size();
        SubagentSpawnRecord rec;
        rec.child_session_id = id;
        cache.push_back(std::move(rec));
        row_index[id] = idx;
      }
      auto& rec = cache[idx];
      if (!parent.empty()) rec.parent_session_id = parent;
      if (rec.started_at_ms == 0) rec.started_at_ms = ds.header.created_at_ms;
      else if (ds.header.created_at_ms > 0) rec.started_at_ms = std::min(rec.started_at_ms, ds.header.created_at_ms);
      // descriptor 缺失时子日志拿不到 descriptor 之后的 timing，不能覆盖父投影已有的结束态/耗时。
      if (timing.descriptor_seen) {
        rec.active_since_ms = timing.active_since_ms;
        rec.duration_ms = timing.settled_ms;
        if (timing.last_ended_ms > 0) rec.ended_at_ms = timing.last_ended_ms;
        rec.last_turn_completed = timing.last_completed;
      }
      if (timing.usage_seen) rec.total_tokens = timing.total_tokens;
      if (!timing.mode.empty()) { rec.mode = timing.mode; rec.external = (timing.mode == "external"); }
      if (!timing.label.empty()) rec.role_title = timing.label;
      if (timing.descriptor_seen) rec.running = (row != nullptr && row->running_bg) || timing.has_active;
      else if (row != nullptr) rec.running = row->running_bg;
      if (rec.role_title.empty() && !ds.title.empty()) rec.role_title = utf::utf8ToWide(ds.title);
    }
  }
  // external 是外部代理的静态目录项：固定 Inactive，不携带运行统计，也不展开其子链。
  std::vector<bool> drop(cache.size(), false);
  for (size_t i = 0; i < cache.size(); ++i) {
    auto& rec = cache[i];
    if (rec.external || rec.mode == "external") {
      rec.external = true;
      rec.running = false; rec.active_since_ms = 0; rec.duration_ms = 0;
      rec.total_tokens = 0; rec.last_turn_completed = false; rec.ended_at_ms = 0;
    }
    std::string parent = rec.parent_session_id;
    for (int guard = 0; guard < 64 && !parent.empty() && parent != active_session_id; ++guard) {
      auto pit = row_index.find(parent);
      if (pit == row_index.end()) break;
      if (cache[pit->second].external) { drop[i] = true; break; }
      parent = cache[pit->second].parent_session_id;
    }
  }
  bool any_drop = false;
  for (bool d : drop) any_drop = any_drop || d;
  if (any_drop) {
    std::vector<SubagentSpawnRecord> kept;
    kept.reserve(cache.size());
    for (size_t i = 0; i < cache.size(); ++i) if (!drop[i]) kept.push_back(std::move(cache[i]));
    cache = std::move(kept);
  }
  row_index.clear();
  for (size_t i = 0; i < cache.size(); ++i) {
    if (!cache[i].child_session_id.empty()) row_index[cache[i].child_session_id] = i;
  }
  // 深度由 parent 链推导，不依赖视觉顺序。
  for (auto& rec : cache) {
    int depth = 0;
    std::string parent = rec.parent_session_id;
    for (int guard = 0; guard < 64 && !parent.empty() && parent != active_session_id; ++guard) {
      auto pit = row_index.find(parent);
      if (pit == row_index.end()) break;
      ++depth;
      parent = cache[pit->second].parent_session_id;
    }
    rec.depth = depth;
  }
  return cache;
}

}  // namespace

namespace {
std::string joinEnvironmentDirKey(const std::vector<std::string>& paths) {
  std::string key;
  for (const auto& path : paths) {
    key += path;
    key.push_back('\n');
  }
  return key;
}
}  // namespace

std::vector<std::string> AppController::collectActiveEnvironmentDirPaths() {
  std::vector<std::string> resource_paths;
  if (workspace_registry_) {
    std::string environment_id;
    if (auto owned = workspace_registry_->resolveBySession(active_session_id_)) {
      environment_id = owned->default_environment_id;
    }
    if (environment_id.empty()) {
      const auto snapshot = workspace_registry_->snapshot();
      const std::string active_path = utf::wideToUtf8(active_workspace_w_);
      for (const auto& [id, workspace] : snapshot->workspaces) {
        auto eit = snapshot->environments.find(workspace.default_environment_id);
        if (eit == snapshot->environments.end() || eit->second.resources.empty() ||
            eit->second.resources.front().path != active_path) continue;
        environment_id = workspace.default_environment_id;
        break;
      }
    }
    if (!environment_id.empty()) {
      const auto snapshot = workspace_registry_->snapshot();
      if (auto eit = snapshot->environments.find(environment_id); eit != snapshot->environments.end()) {
        for (const auto& resource : eit->second.resources) {
          if (resource.kind == "dir" && !resource.path.empty()) resource_paths.push_back(resource.path);
        }
      }
    }
  }
  // 上游取会话创建目录；会话列表尚未载入时回退当前执行目录与工作区路径。
  std::string main_dir;
  for (const auto& row : sessions_) {
    if (row.id == active_session_id_ && !row.cwd.empty()) { main_dir = row.cwd; break; }
  }
  if (main_dir.empty()) main_dir = active_environment_cwd_;
  if (!main_dir.empty() && main_dir.front() == '/' && !main_dir.starts_with("ssh://")) {
    // SSH 执行环境把 cwd 归一化为远端 POSIX 路径；补回 ssh://host 前缀，避免被当成本地路径检查或与资源重复。
    std::string ssh_host;
    for (const auto& res : resource_paths) {
      if (!res.starts_with("ssh://")) continue;
      const size_t slash = res.find('/', 6);
      ssh_host = res.substr(0, slash);
      break;
    }
    if (!ssh_host.empty()) main_dir = ssh_host + main_dir;
    else main_dir.clear();
  }
  if (main_dir.empty() && !active_workspace_w_.empty()) main_dir = utf::wideToUtf8(active_workspace_w_);
  std::vector<std::string> dirs;
  if (!main_dir.empty()) dirs.push_back(main_dir);
  for (const auto& res : resource_paths) {
    if (std::find(dirs.begin(), dirs.end(), res) != dirs.end()) continue;
    dirs.push_back(res);
  }
  return dirs;
}

void AppController::startEnvironmentResourcesCheck(const std::vector<std::string>& paths, const std::string& key) {
  if (paths.empty() || !workspace_registry_ || environment_resources_check_in_flight_) return;
  if (key != environment_resources_key_) {
    environment_resources_key_ = key;
    environment_resources_available_.assign(paths.size(), true);
  }
  environment_resources_check_in_flight_ = true;
  const uint64_t generation = ++environment_resources_check_gen_;
  std::vector<agent::DirectoryResource> checks;
  checks.reserve(paths.size());
  for (const auto& path : paths) checks.push_back(agent::DirectoryResource{"dir", path});
  auto weak = weak_from_this();
  auto alive = ui_alive_;
  auto registry = workspace_registry_;
  std::thread([weak, alive, registry, checks = std::move(checks), key, generation]() mutable {
    std::vector<bool> available(checks.size(), true);
    if (registry) {
      auto checked = registry->checkResources(checks);
      if (checked) {
        for (size_t i = 0; i < checked.value().items.size() && i < available.size(); ++i) {
          available[i] = checked.value().items[i].available;
        }
      }
    }
    if (!alive || !alive->load(std::memory_order_acquire)) return;
    auto self = weak.lock();
    if (!self) return;
    self->postUi([weak, alive, key, generation, available = std::move(available)]() mutable {
      if (!alive || !alive->load(std::memory_order_acquire)) return;
      auto self = weak.lock();
      if (!self) return;
      if (self->environment_resources_check_gen_ != generation) return;
      self->environment_resources_check_in_flight_ = false;
      if (self->environment_resources_key_ == key) self->environment_resources_available_ = std::move(available);
      self->notifyUiChanged();
    }, el::PostScope::Recompose);
  }).detach();
}

bool AppController::forgeCardsUnfolded(const std::string& session_id) const {
  return forge_cards_unfolded_.contains(session_id);
}

void AppController::setForgeCardsUnfolded(const std::string& session_id, bool unfolded) {
  if (unfolded) forge_cards_unfolded_.insert(session_id);
  else forge_cards_unfolded_.erase(session_id);
  notifyUiChanged();
}

bool AppController::forgeCardExpanded(const std::string& session_id, const std::string& key, bool default_value) const {
  auto sit = forge_card_expanded_by_session_.find(session_id);
  if (sit == forge_card_expanded_by_session_.end()) return default_value;
  auto it = sit->second.find(key);
  return it == sit->second.end() ? default_value : it->second;
}

void AppController::setForgeCardExpanded(const std::string& session_id, const std::string& key, bool expanded) {
  forge_card_expanded_by_session_[session_id][key] = expanded;
  notifyUiChanged();
}

void AppController::refreshEnvironmentResourcesCheck() {
  if (!workspace_registry_) return;
  const auto paths = collectActiveEnvironmentDirPaths();
  if (paths.empty()) return;
  startEnvironmentResourcesCheck(paths, joinEnvironmentDirKey(paths));
}

SessionPanelSnapshot AppController::buildActiveSessionPanelSnapshot() {
  SessionActivityInputs in;
  in.english = isEnglish();
  in.tr = [this](const wchar_t* zh, const wchar_t* en) { return std::wstring(tr(zh, en)); };
  in.session_id = active_session_id_;
  in.workspace_utf8 = utf::wideToUtf8(active_workspace_w_);
  if (workspace_registry_) {
    if (auto owned = workspace_registry_->resolveBySession(active_session_id_)) {
      in.workspace_id = owned->id;
      in.workspace_name = utf::utf8ToWide(owned->title);
    }
  }
  in.environment_id = active_environment_id_;
  in.environment_cwd = active_environment_cwd_;
  // 环境分栏目录：主目录（会话 cwd）在前，随后是工作区保存环境的其它目录；渲染只读后台检查缓存。
  std::vector<SessionEnvironmentFolder> environment_dirs;
  {
    const auto dir_paths = collectActiveEnvironmentDirPaths();
    const std::string dir_key = joinEnvironmentDirKey(dir_paths);
    std::vector<bool> availability(dir_paths.size(), true);
    if (!dir_paths.empty()) {
      if (environment_resources_key_ == dir_key && environment_resources_available_.size() == dir_paths.size()) {
        availability = environment_resources_available_;
      } else if (!environment_resources_check_in_flight_) {
        startEnvironmentResourcesCheck(dir_paths, dir_key);
      }
    }
    environment_dirs.reserve(dir_paths.size());
    for (size_t i = 0; i < dir_paths.size(); ++i) {
      environment_dirs.push_back(SessionEnvironmentFolder{dir_paths[i], availability[i], i == 0});
    }
  }
  in.environment_dirs = &environment_dirs;
  // 完整子代理目录：按响应式记录指纹在后台重建，UI 只读缓存，不在渲染路径同步扫盘。
  std::vector<SubagentSpawnRecord> store_subagents =
      subagent_catalog_store_.descendants(active_session_id_);
  uint64_t catalog_fp = 14695981039346656037ULL;
  auto mix_int = [&catalog_fp](uint64_t v) {
    catalog_fp ^= v + 0x9e3779b97f4a7c15ULL + (catalog_fp << 6) + (catalog_fp >> 2);
  };
  auto mix_str = [&](std::string_view s) {
    mix_int(static_cast<uint64_t>(s.size()));
    for (unsigned char c : s) { catalog_fp ^= c; catalog_fp *= 1099511628211ULL; }
  };
  auto mix_wstr = [&](std::wstring_view s) {
    mix_int(static_cast<uint64_t>(s.size()));
    for (wchar_t c : s) mix_int(static_cast<uint32_t>(c));
  };
  mix_str(active_session_id_);
  for (const auto& s : sessions_) {
    if (s.origin != "subagent") continue;
    mix_str(s.id); mix_wstr(s.title); mix_str(s.parent_session_id); mix_str(s.origin);
    mix_int(static_cast<uint64_t>(s.modified_ms)); mix_int(static_cast<uint64_t>(s.created_ms));
    mix_int(s.running_bg); mix_int(s.failed); mix_int(s.archived); mix_int(s.blank);
    mix_str(s.pending_interaction);
  }
  for (const auto& sa : store_subagents) {
    mix_str(sa.child_session_id); mix_str(sa.call_id); mix_str(sa.parent_session_id); mix_str(sa.mode);
    mix_wstr(sa.name); mix_wstr(sa.agent_type); mix_wstr(sa.role_title);
    mix_wstr(sa.prompt_preview); mix_wstr(sa.result_summary);
    mix_int(static_cast<uint64_t>(sa.turn)); mix_int(static_cast<uint64_t>(sa.duration_ms));
    mix_int(static_cast<uint64_t>(sa.total_tokens)); mix_int(static_cast<uint64_t>(sa.started_at_ms));
    mix_int(static_cast<uint64_t>(sa.ended_at_ms)); mix_int(static_cast<uint64_t>(sa.active_since_ms));
    mix_int(static_cast<uint64_t>(sa.depth)); mix_int(sa.external); mix_int(sa.running);
    mix_int(sa.failed); mix_int(sa.last_turn_completed);
  }
  const int64_t catalog_now = nowEpochMs();
  const bool root_changed = subagent_catalog_root_ != active_session_id_;
  if (root_changed) {
    subagent_catalog_root_ = active_session_id_;
    subagent_catalog_fp_ = 0;
    subagent_catalog_built_ms_ = 0;
    subagent_catalog_refresh_scheduled_ = false;
    ++subagent_catalog_generation_;
    if (subagent_catalog_workers_->load(std::memory_order_acquire) == 0) subagent_catalog_refreshing_ = false;
  }
  bool live_subagents = false;
  for (const auto& r : store_subagents) {
    if (!r.external && (r.running || r.active_since_ms > 0)) { live_subagents = true; break; }
  }
  const bool fp_dirty = root_changed || catalog_fp != subagent_catalog_fp_;
  // 运行中的子会话会持续写日志但未必改会话行字段：最多每 2 秒后台重读 timing/usage。
  const bool live_stale = live_subagents && subagent_catalog_built_ms_ > 0 &&
                          catalog_now - subagent_catalog_built_ms_ >= 2000;
  const int64_t refresh_interval = fp_dirty ? 1000 : 2000;
  if ((fp_dirty || live_stale) && !subagent_catalog_refreshing_) {
    const int64_t elapsed = catalog_now - subagent_catalog_built_ms_;
    if (session_mgr_ && !active_session_id_.empty()) {
      if (subagent_catalog_built_ms_ == 0 || elapsed >= refresh_interval) {
        if (subagent_catalog_workers_->load(std::memory_order_acquire) == 0) {
          const uint64_t fp = catalog_fp;
          const uint64_t gen = ++subagent_catalog_generation_;
          subagent_catalog_refreshing_ = true;
          auto weak = weak_from_this();
          auto alive = ui_alive_;
          auto workers = subagent_catalog_workers_;
          auto mgr = session_mgr_;
          auto sessions_copy = sessions_;
          auto base = subagent_catalog_store_.recordsFor(active_session_id_);
          workers->fetch_add(1, std::memory_order_acq_rel);
          std::thread([weak, alive, workers, mgr, sessions_copy = std::move(sessions_copy), base = std::move(base),
                       root = active_session_id_, fp, gen]() mutable {
            struct WorkerGuard {
              std::shared_ptr<std::atomic<int>> count;
              ~WorkerGuard() { count->fetch_sub(1, std::memory_order_acq_rel); }
            } guard{workers};
            auto rows = buildSubagentCatalog(std::move(base), sessions_copy, mgr, root);
            if (!alive || !alive->load(std::memory_order_acquire)) return;
            auto self = weak.lock();
            if (!self) return;
            self->postUi([weak, alive, rows = std::move(rows), root, fp, gen]() mutable {
              if (!alive || !alive->load(std::memory_order_acquire)) return;
              auto self = weak.lock();
              if (!self) return;
              if (gen == self->subagent_catalog_generation_ && root == self->active_session_id_) {
                // 完整后代目录按各自直接父归并到同一个 Store；后续读取仍只走内存。
                self->subagent_catalog_store_.applyDescendantSnapshot(root, rows);
                self->syncSubagentCatalogDerived();
                self->subagent_catalog_fp_ = fp;
                self->subagent_catalog_built_ms_ = nowEpochMs();
              }
              self->subagent_catalog_refreshing_ = false;
              self->notifyUiChanged();
            }, el::PostScope::Recompose);
          }).detach();
        } else if (!subagent_catalog_refresh_scheduled_) {
          // 单 worker 正在收尾时短暂重试，避免权限/代际变化后的空窗。
          subagent_catalog_refresh_scheduled_ = true;
          auto weak = weak_from_this();
          el::postDelayed(0.05, [weak]() {
            if (auto self = weak.lock()) {
              self->subagent_catalog_refresh_scheduled_ = false;
              self->notifyUiChanged();
            }
          });
        }
      } else if (!subagent_catalog_refresh_scheduled_) {
        subagent_catalog_refresh_scheduled_ = true;
        auto weak = weak_from_this();
        const double delay = static_cast<double>(refresh_interval - elapsed) / 1000.0;
        el::postDelayed(delay, [weak]() {
          if (auto self = weak.lock()) {
            self->subagent_catalog_refresh_scheduled_ = false;
            self->notifyUiChanged();
          }
        });
      }
    } else {
      auto rows = buildSubagentCatalog(subagent_catalog_store_.recordsFor(active_session_id_),
                                       sessions_, nullptr, active_session_id_);
      subagent_catalog_store_.applyDescendantSnapshot(active_session_id_, rows);
      syncSubagentCatalogDerived();
      subagent_catalog_fp_ = catalog_fp;
      subagent_catalog_built_ms_ = catalog_now;
    }
  }
  store_subagents = subagent_catalog_store_.descendants(active_session_id_);
  in.subagents = &store_subagents;
  in.all_sessions = &sessions_;
  in.sidechat_enabled = isSidechatEnabled();
  in.team = &active_team_projection_;
  std::vector<SessionJobSummary> session_jobs;
  if (!active_session_id_.empty()) {
    for (const auto& j : exec::BackgroundJobManager::shared().listJobs(active_session_id_)) {
      SessionJobState state = SessionJobState::Running;
      switch (j.lifecycle) {
        case exec::JobLifecycle::Running: state = SessionJobState::Running; break;
        case exec::JobLifecycle::Stopping: state = SessionJobState::Stopping; break;
        case exec::JobLifecycle::Completed: state = SessionJobState::Completed; break;
        case exec::JobLifecycle::Failed: state = SessionJobState::Failed; break;
        case exec::JobLifecycle::Canceled: state = SessionJobState::Canceled; break;
      }
      SessionJobSummary summary;
      summary.id = j.job_id;
      summary.session_id = j.session_id;
      summary.command = utf::utf8ToWide(j.command);
      summary.description = j.description;
      summary.kind = j.kind;
      summary.progress = j.progress;
      summary.detail = j.detail;
      summary.state = state;
      summary.exit_code = j.exit_code;
      summary.started_at_ms = j.started_at_ms;
      summary.finished_at_ms = j.finished_at_ms;
      summary.output_preview = utf::utf8ToWide(j.combined_output_preview);
      summary.has_output = j.isRunning() || !j.combined_output_preview.empty();
      summary.may_stop = (j.session_id == active_session_id_) && j.lifecycle == exec::JobLifecycle::Running;
      session_jobs.push_back(std::move(summary));
    }
  }
  in.jobs = &session_jobs;

  std::vector<plugin::ForgePrSummaryItem> forge_requests;
  std::vector<SessionChangeRequestCard> forge_cards;
  SessionForgeSignIn forge_signin_state;
  bool has_forge_signin = false;
  if (plugin_mgr_ && !in.workspace_utf8.empty()) {
    if (auto forge = plugin_mgr_->services().get<plugin::ForgeService>()) {
      // 仅在面板可见且会话/工作区发生切换时触发一次刷新；渲染路径不再周期性发起网络请求。
      bool context_changed = false;
      if (isSessionPanelPinned() || isSessionPanelOverlayOpen()) {
        const std::string context_key = active_session_id_ + "|" + in.workspace_utf8;
        if (session_panel_forge_context_ != context_key) {
          session_panel_forge_context_ = context_key;
          context_changed = true;
          onWindowActivatedForForgeRefresh();
        }
      } else {
        session_panel_forge_context_.clear();
      }
      const auto fv = forge->snapshotForWorkspace(in.workspace_utf8);
      // 切会话/工作区时若快照仍为空且焦点节流跳过了刷新，直接为当前工作区发起一次拉取。
      if (context_changed && fv.readiness == plugin::ForgePrView::Readiness::Idle) {
        forge->requestRefresh(active_session_id_, in.workspace_utf8);
      }
      in.forge_branch = fv.head_branch;
      if (fv.readiness == plugin::ForgePrView::Readiness::Ready && fv.number > 0) {
        in.forge_pr_number = fv.number;
        in.forge_pr_title = fv.title;
        in.forge_checks_rollup = fv.checks_rollup;
      }
      auto fill_card_from_view = [](SessionChangeRequestCard& card, const plugin::ForgePrView& view) {
        card.url = view.url;
        card.title = view.title;
        card.host = view.host;
        card.forge_kind = view.forge_kind;
        card.head_branch = view.head_branch;
        card.base_branch = view.base_branch;
        card.state = view.state.empty() ? "OPEN" : view.state;
        card.merge_state = view.merge_state;
        card.review_decision = view.review_decision;
        card.head_sha = view.head_sha;
        card.checks_rollup = view.checks_rollup;
        card.number = view.number;
        card.additions = view.additions;
        card.deletions = view.deletions;
        card.draft = view.draft;
        card.has_snapshot = true;
        card.loading = false;
        card.auto_merge_enabled = view.auto_merge_enabled;
        card.action_busy = view.action_busy;
        card.last_action_error = view.last_action_error;
        card.checks = view.checks;
        std::unordered_set<std::string> threads;
        for (const auto& comment : view.comments) {
          if (comment.resolved) continue;
          threads.insert(comment.thread_id.empty() ? comment.id : comment.thread_id);
        }
        card.unresolved_threads = static_cast<int>(threads.size());
      };
      // 只把真实 Forge 快照的 OPEN PR/MR 与当前 PR 合成一个去重列表；GitHub 的 open_prs 含历史状态，过滤交给 hub。
      std::unordered_set<std::string> seen_urls;
      auto request_key = [](const plugin::ForgePrSummaryItem& item) {
        if (!item.url.empty()) return item.url;
        return item.host + "/" + item.repo_slug + "#" + std::to_string(item.number);
      };
      const bool current_ready = (fv.readiness == plugin::ForgePrView::Readiness::Ready ||
                                 fv.readiness == plugin::ForgePrView::Readiness::Loading) &&
                                fv.number > 0 && !fv.url.empty();
      if (current_ready) {
        plugin::ForgePrSummaryItem cur;
        cur.number = fv.number; cur.host = fv.host; cur.repo_slug = fv.repo_slug;
        cur.title = fv.title; cur.head_branch = fv.head_branch; cur.state = fv.state;
        cur.url = fv.url; cur.draft = fv.draft;
        seen_urls.insert(request_key(cur));
        forge_requests.push_back(std::move(cur));
        SessionChangeRequestCard card;
        card.key = in.workspace_utf8;
        fill_card_from_view(card, fv);
        forge_cards.push_back(std::move(card));
      }
      // URL 快照一次只派发一个，避免多个沙箱 gh 进程并发争用 ACL；当前工作区快照失败时仍可独立拉取 URL 卡片。
      bool url_in_flight = false;
      for (const auto& pr : fv.open_prs) {
        if (pr.state != "OPEN" || pr.url.empty() || pr.url == fv.url) continue;
        const auto probe = forge->snapshotForWorkspace("url:" + pr.url);
        if (probe.readiness == plugin::ForgePrView::Readiness::Loading) { url_in_flight = true; break; }
      }
      for (const auto& item : fv.open_prs) {
        if (item.state != "OPEN") continue;
        if (!seen_urls.insert(request_key(item)).second) continue;
        forge_requests.push_back(item);
        SessionChangeRequestCard card;
        const std::string url_key = !item.url.empty() ? ("url:" + item.url) : request_key(item);
        card.key = url_key;
        card.url = item.url;
        card.title = item.title;
        card.host = item.host;
        card.forge_kind = item.host.find("gitlab") != std::string::npos ? "gitlab" : "github";
        card.head_branch = item.head_branch;
        card.state = item.state;
        card.number = item.number;
        card.draft = item.draft;
        auto url_view = forge->snapshotForWorkspace(url_key);
        // 折叠时只加载可见的前三张卡片；展开后再按需拉取其余 PR/MR 的完整快照。
        const bool cards_unfolded = forge_cards_unfolded_.contains(active_session_id_);
        const bool may_inspect = cards_unfolded || forge_cards.size() < 3;
        if (!item.url.empty() && may_inspect && !url_in_flight) {
          const std::string request_id = active_session_id_ + "|" + item.url;
          // Idle 表示请求尚未真正入队/完成（例如上一次被忽略）；此时重发，接受后快照立即进入 Loading。
          const bool never_requested = forge_requested_urls_.insert(request_id).second;
          const bool idle_lost = url_view.readiness == plugin::ForgePrView::Readiness::Idle;
          if (url_view.readiness != plugin::ForgePrView::Readiness::Ready &&
              url_view.readiness != plugin::ForgePrView::Readiness::Loading && (never_requested || idle_lost)) {
            forge->requestInspectUrl(active_session_id_, item.url);
            url_view = forge->snapshotForWorkspace(url_key);
            url_in_flight = true;
          }
        }
        if (url_view.readiness == plugin::ForgePrView::Readiness::Ready && url_view.number > 0) {
          fill_card_from_view(card, url_view);
        } else {
          card.loading = url_view.readiness == plugin::ForgePrView::Readiness::Idle ||
                         url_view.readiness == plugin::ForgePrView::Readiness::Loading;
          if (!card.loading) card.load_error = url_view.status_message;
        }
        forge_cards.push_back(std::move(card));
      }
      if (fv.readiness == plugin::ForgePrView::Readiness::Unauthenticated ||
          fv.readiness == plugin::ForgePrView::Readiness::CliUnavailable) {
        has_forge_signin = true;
        const bool gitlab = fv.forge_kind == "gitlab";
        forge_signin_state.host = !fv.host.empty() ? fv.host : (gitlab ? "gitlab.com" : "github.com");
        forge_signin_state.forge = fv.forge_kind.empty() ? (gitlab ? "gitlab" : "github") : fv.forge_kind;
        forge_signin_state.command = fv.sign_in_command;
        forge_signin_state.message = fv.status_message;
        forge_signin_state.tool_missing = fv.readiness == plugin::ForgePrView::Readiness::CliUnavailable;
      }
      in.forge_change_requests = &forge_requests;
      in.change_requests = &forge_cards;
      if (has_forge_signin) in.forge_signin = &forge_signin_state;
    }
  }
  std::vector<plugin::CuaSessionAppRow> cua_apps;
  if (plugin_mgr_ && !active_session_id_.empty()) {
    if (auto cua = plugin_mgr_->services().get<plugin::CuaAccessService>()) {
      cua_apps = cua->listSessionApps(active_session_id_);
      if (!cua_apps.empty()) in.cua_apps = &cua_apps;
    }
  }
  return buildSessionPanelSnapshot(in);
}

void AppController::forkSideSession(std::string initial_prompt, el::dock::PaneId target_pane) {
  if (update_install_locked_ || !isSidechatEnabled()) return;
  if (active_session_id_.empty() || active_log_path_.empty()) {
    showSidebarToast(std::wstring(tr(L"请先开始对话后再使用 /side 侧边对话",
                                     L"Start a conversation before opening a side chat")),
                     ToastTone::Warning);
    return;
  }
  for (const auto& s : sessions_) {
    if (s.id == active_session_id_) {
      if (compat::isSubagentOrigin(s.origin)) {
        showSidebarToast(std::wstring(tr(L"子智能体会话不能发起侧边对话",
                                         L"A subagent session cannot start a side chat")),
                         ToastTone::Warning);
        return;
      }
      if (compat::isSideOrigin(s.origin)) {
        showSidebarToast(std::wstring(tr(L"侧边对话不支持再次嵌套分支",
                                         L"Side chats cannot be nested")),
                         ToastTone::Warning);
        return;
      }
      break;
    }
  }

  ForkSessionDiskRequest req;
  req.parent_id = active_session_id_;
  req.src_log_path = active_log_path_;
  req.base_title = active_session_title_;
  req.cut_mode = ForkCutMode::HeadWithClosers;
  req.origin_override = "side";

  auto self = shared_from_this();
  pool_.post([self,
              req = std::move(req),
              initial_prompt = std::move(initial_prompt),
              target_pane]() mutable {
    req.english = self->liveProjectionPrefs().english;
    self->syncLiveParentBeforeFork(req);
    auto res = createForkedSessionOnDisk(*self->session_store_, req);
    if (!res) {
      const auto err = utf::utf8ToWide(res.error().message);
      self->postUi([self, err]() { self->showSidebarToast(err, ToastTone::Warning); }, el::PostScope::Recompose);
      return;
    }
    self->syncForkedSessionSummary(res.value().row);
    const std::string child_id = res.value().row.id;
    const std::wstring child_title = res.value().row.title;
    if (!initial_prompt.empty() && self->session_mgr_) {
      if (auto drv = self->session_mgr_->wakeupDriver()) {
        (void)drv->wakeSession(child_id, initial_prompt, {{"kind", "user"}}, agent::InboxTarget::NextTurn);
      } else if (auto attached = self->session_mgr_->attachSessionById(child_id); attached) {
        attached.value()->enqueueMessage(initial_prompt, agent::InboxTarget::NextTurn);
      }
    }
    const bool has_initial = !initial_prompt.empty();
    self->postUi([self, forked = std::move(res.value()), child_id, child_title, has_initial, target_pane]() mutable {
      self->upsertSessionRow(std::move(forked.row), true);
      if (has_initial) self->notifySidechatUsageIfNeeded(child_id);
      self->rebuildWorkspaceGroups(self->known_workspaces_);
      self->openSessionInDock(child_id, child_title, target_pane);
    }, el::PostScope::Recompose);
  });
}

// 拖拽侧栏会话到输入框松手后，在光标位点插入 @session:<id> 引用令牌并聚焦输入框
void AppController::insertSessionReferenceAtCaret(const std::string& session_id) {
  if (session_id.empty() || session_id == active_session_id_) return;
  const std::wstring token = L"@session:" + utf::utf8ToWide(session_id);
  size_t pos = composer_draft_.size();
  if (composer_caret_pos_ >= 0 && static_cast<size_t>(composer_caret_pos_) <= composer_draft_.size()) {
    pos = static_cast<size_t>(composer_caret_pos_);
  }
  const bool need_lead_space = (pos > 0 && !std::iswspace(composer_draft_[pos - 1]));
  const bool need_trail_space = (pos >= composer_draft_.size() || !std::iswspace(composer_draft_[pos]));
  std::wstring insert_str;
  if (need_lead_space) insert_str.push_back(L' ');
  insert_str += token;
  if (need_trail_space) insert_str.push_back(L' ');
  composer_draft_.insert(pos, insert_str);
  const int new_caret = static_cast<int>(pos + insert_str.size());
  composer_caret_pos_ = new_caret;
  requestComposerCaretAt(new_caret);
  saveCurrentSessionDraft();
  requestFocusComposer();
}

// 侧边对话助手回复「引用到主对话」：格式化为 Markdown 引用块写入主会话输入框并退出 Dock 全屏
void AppController::insertSidechatQuoteToMain(std::wstring quote_text) {
  if (quote_text.empty()) return;
  quoteTextToComposer(quote_text);
  if (dock_state_.isFullscreen()) {
    dock_state_.setFullscreen(false);
  }
  dock_focused_ = false;
  requestFocusComposer();
}

// 侧边对话首次真正发生用户对话使用时，向源主会话写入 ignorable:true 的 plugin:client-ui-sidechat/forked 事件
void AppController::notifySidechatUsageIfNeeded(const std::string& sid) {
  if (!isSidechatEnabled() || sid.empty() || notified_sidechat_parents_.contains(sid)) return;
  std::string parent_id;
  int64_t child_created_ms = 0;
  for (const auto& r : sessions_) {
    if (r.id == sid) {
      if (!compat::isSideOrigin(r.origin) || r.parent_session_id.empty()) return;
      parent_id = r.parent_session_id;
      child_created_ms = r.created_ms > 0 ? r.created_ms : nowEpochMs();
      break;
    }
  }
  if (parent_id.empty()) return;
  notified_sidechat_parents_.insert(sid);

  std::filesystem::path parent_log;
  for (const auto& r : sessions_) {
    if (r.id == parent_id) {
      parent_log = r.log_path;
      break;
    }
  }
  if (parent_id == active_session_id_) {
    if (std::find(active_side_conversation_ids_.begin(), active_side_conversation_ids_.end(), sid) ==
        active_side_conversation_ids_.end()) {
      active_side_conversation_ids_.push_back(sid);
    }
  }

  auto self = shared_from_this();
  sessionStrandFor(parent_id)->post([self, parent_id, parent_log, child_id = sid, child_created_ms]() {
    // 记录 schema（严格模式）：{ sourceId, childId, childCreatedAt }
    nlohmann::json payload = {
        {"sourceId", parent_id},
        {"childId", child_id},
        {"childCreatedAt", child_created_ms},
    };
    if (auto live = self->findLiveAgentFor(parent_id)) {
      (void)live->appendPluginEvent("client-ui-sidechat", "forked", std::move(payload));
      return;
    }
    if (parent_log.empty() || !self->session_store_) return;
    auto wh = self->session_store_->openForWrite(parent_log);
    if (!wh) return;
    compat::SessionEvent ev;
    ev.seq = wh.value().nextSeq();
    ev.time_ms = nowEpochMs();
    ev.type = std::string(compat::kSidechatForkedRecordType);
    ev.ignorable = true;
    ev.data = std::move(payload);
    (void)wh.value().appendEvents({std::move(ev)});
    wh.value().close();
    self->invalidateCachedSessionIndex(parent_log);
  });
}

// 关闭最后一个指向未曾使用的侧边对话的 Dock 标签时，静默归档避免留下垃圾空会话
void AppController::archiveUnusedSidechatIfClosed(const std::string& sid) {
  if (!isSidechatEnabled() || sid.empty() || notified_sidechat_parents_.contains(sid)) return;
  std::filesystem::path log_path;
  bool is_side = false;
  for (const auto& r : sessions_) {
    if (r.id == sid) {
      is_side = compat::isSideOrigin(r.origin);
      log_path = r.log_path;
      if (r.archived) return;
      break;
    }
  }
  if (!is_side || log_path.empty()) return;

  // 若仍有其他 Dock 标签展示同一侧边对话，暂不归档（tab.contentId 为裸 session_id）
  if (auto dm = dock_state_.dockModel()) {
    const std::wstring target_cid = utf::utf8ToWide(sid);
    for (const auto& [_, pane] : dm->state().panes) {
      for (const auto& tid : pane.tabs) {
        if (const auto* tab = dm->findTab(tid); tab && tab->kind == L"session" && tab->contentId == target_cid) {
          return;
        }
      }
    }
  }

  auto self = shared_from_this();
  pool_.post([self, sid, log_path]() {
    bool has_new_activity = false;
    bool past_fork_divider = false;
    (void)self->session_store_->scanSession(log_path, [&](compat::SessionEvent&& ev) {
      if (ev.type == "session/fork") {
        past_fork_divider = true;
        return true;
      }
      if (!past_fork_divider) return true;
      if (ev.type == "turn/start" || ev.type == "user/message" || ev.type == "command/run" ||
          ev.type == "compaction/start" || ev.type == "compaction/summary" ||
          ev.type == "agent/inbox/spliced") {
        has_new_activity = true;
        return false;
      }
      return true;
    });
    if (has_new_activity) return;
    self->postUi([self, sid]() {
      self->setSessionArchived(sid, true, /*silent=*/true);
    }, el::PostScope::Recompose);
  });
}

}  // namespace dsh::ui
