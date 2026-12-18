#include "ui/state/app_controller.h"

#include "ui/widgets/markdown_image_cache.h"

#include "agent/agent_loop.h"
#include "agent/goal_state.h"
#include "agent/preset_registry.h"
#include "agent/session_manager.h"
#include "agent/surface.h"
#include "base/crypto.h"
#include "base/time_utils.h"
#include "base/utf.h"
#include "compat/paths.h"
#include "compat/session_store.h"
#include "plugin/services/action_cards_service.h"
#include "plugin/services/observability_services.h"
#include "plugin/services/worktree_service.h"
#include "ui/model/session_projector.h"
#include "ui/model/trajectory_projector.h"
#include "ui/theme/dsh_theme.h"

#include <algorithm>
#include <cctype>
#include <cwctype>
#include <sstream>
#include <unordered_set>

#ifdef _WIN32
#  ifndef NOMINMAX
#    define NOMINMAX
#  endif
#  include <malloc.h>
#  include <windows.h>
#  include <shellapi.h>
#endif

namespace dsh::ui {

namespace {

constexpr int64_t kLiveStatsThrottleMs = 500;

int64_t steadyNowMs() noexcept {
  return std::chrono::duration_cast<std::chrono::milliseconds>(
             std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

// 运行期统计刷新节流状态（仅 UI 线程访问）
struct LiveStatsThrottleState {
  const AppController* owner = nullptr;
  std::string sid;
  int64_t last_dispatch_steady_ms = 0;
  bool deferred_retry_armed = false;
};

LiveStatsThrottleState& liveStatsThrottle() noexcept {
  static LiveStatsThrottleState st;
  return st;
}

SessionViewProjector::Options makeOptsFromPrefs(const AppController::LiveProjectionPrefs& prefs,
                                                std::string session_id,
                                                std::string workspace_utf8,
                                                const agent::ToolRegistry* tools,
                                                bool session_live,
                                                bool include_trajectory,
                                                bool skip_initial_system_prompt = false,
                                                int max_materialized_turns = 0,
                                                std::string session_origin = {},
                                                std::optional<std::string> initial_header_preset = std::nullopt) {
  SessionViewProjector::Options opts;
  opts.session_id = std::move(session_id);
  opts.workspace_utf8 = std::move(workspace_utf8);
  opts.session_origin = std::move(session_origin);
  opts.initial_header_preset = initial_header_preset.value_or("");
  opts.step_display_mode = prefs.step_display_mode;
  opts.step_collapse_timing = prefs.step_collapse_timing;
  opts.folded_replies = prefs.folded_replies;
  opts.english = prefs.english;
  opts.session_live = session_live;
  opts.include_trajectory = include_trajectory;
  opts.skip_initial_system_prompt = skip_initial_system_prompt;
  opts.max_materialized_turns = max_materialized_turns;
  opts.tools = tools;
  return opts;
}

}  // namespace

std::string AppController::resolveSessionOriginForId(std::string_view sid) const {
  if (sid.empty()) return {};
  if (sid == active_session_id_ && !active_session_origin_.empty()) return active_session_origin_;
  for (const auto& r : sessions_) {
    if (r.id == sid) return r.origin;
  }
  return {};
}

std::optional<std::string> AppController::resolveHeaderPresetForId(std::string_view sid) const {
  if (sid.empty()) return std::nullopt;
  for (const auto& r : sessions_) {
    if (r.id == sid) {
      return r.agent_preset.empty() ? std::nullopt : std::optional<std::string>(r.agent_preset);
    }
  }
  return std::nullopt;
}

void AppController::syncLiveProjectionPrefs() {
  LiveProjectionPrefs next;
  next.step_display_mode = config_.step_display_mode;
  next.step_collapse_timing = config_.step_collapse_timing;
  next.folded_replies = config_.folded_replies;
  next.english = !config_.language.starts_with("zh");
  bool changed = false;
  {
    std::scoped_lock lk(proj_prefs_mu_);
    changed = !(live_proj_prefs_ == next);
    live_proj_prefs_ = std::move(next);
  }
  // 展示密度、折叠时机或语言变更时清空尾窗视图缓存，同时保留展示无关的帧索引缓存
  if (changed) {
    cached_tail_views_.clear();
  }
}

AppController::LiveProjectionPrefs AppController::liveProjectionPrefs() const {
  std::scoped_lock lk(proj_prefs_mu_);
  return live_proj_prefs_;
}

uint64_t AppController::nextProjectionEpoch() noexcept {
  return projection_epoch_.fetch_add(1, std::memory_order_acq_rel) + 1;
}

void AppController::scheduleDeferredHeapTrim() {
#if defined(_WIN32)
  const uint64_t gen = ++deferred_heap_trim_gen_;
  auto self = shared_from_this();
  // 防抖延迟 2 秒后再执行后台堆整理，绝不阻塞切会话与向上翻页关键路径
  el::postDelayed(2.0, [self, gen]() {
    if (!self->ui_alive_->load(std::memory_order_acquire)) return;
    if (self->deferred_heap_trim_gen_ != gen) return;
    self->pool_.post([]() {
      _heapmin();
    });
  });
#endif
}

std::shared_ptr<compat::SessionLogIndex> AppController::findCachedSessionIndex(
    const std::filesystem::path& log_path) const {
  if (log_path.empty()) return nullptr;
  std::error_code ec;
  const auto native_path = compat::toNativeLongPath(log_path);
  const auto clean_path = compat::stripNativeLongPathPrefix(log_path);
  const uint64_t fsize = std::filesystem::file_size(native_path, ec);
  if (ec) return nullptr;
  const auto mtime = std::filesystem::last_write_time(native_path, ec);
  const int64_t mtime_ns = ec ? 0 : mtime.time_since_epoch().count();

  std::scoped_lock lk(session_index_cache_mu_);
  for (auto it = session_index_cache_.begin(); it != session_index_cache_.end(); ++it) {
    if (*it && (*it)->log_path == clean_path) {
      if ((*it)->file_size == fsize && (*it)->mtime_ns == mtime_ns) {
        auto hit = *it;
        if (it != session_index_cache_.begin()) {
          session_index_cache_.erase(it);
          session_index_cache_.push_front(hit);
        }
        return hit;
      }
      session_index_cache_.erase(it);
      return nullptr;
    }
  }
  return nullptr;
}

void AppController::storeCachedSessionIndex(std::shared_ptr<compat::SessionLogIndex> index) const {
  if (!index || index->log_path.empty()) return;
  std::scoped_lock lk(session_index_cache_mu_);
  for (auto it = session_index_cache_.begin(); it != session_index_cache_.end(); ++it) {
    if (*it && (*it)->log_path == index->log_path) {
      session_index_cache_.erase(it);
      break;
    }
  }
  session_index_cache_.push_front(std::move(index));
  while (session_index_cache_.size() > kSessionIndexCacheCapacity) {
    session_index_cache_.pop_back();
  }
}

bool AppController::isSessionIndexFresh(const compat::SessionLogIndex& index,
                                        const std::filesystem::path& log_path,
                                        bool allow_append_growth) const {
  if (log_path.empty()) return false;
  std::error_code ec;
  const auto native_path = compat::toNativeLongPath(log_path);
  const auto clean_path = compat::stripNativeLongPathPrefix(log_path);
  if (index.log_path != clean_path) return false;
  const uint64_t fsize = std::filesystem::file_size(native_path, ec);
  if (ec) return false;
  if (allow_append_growth) {
    // 运行中仅允许日志只追加增长（已落盘历史轮帧不可变），若发生截断或压缩重写则强制失效
    return fsize >= index.file_size;
  }
  const auto mtime = std::filesystem::last_write_time(native_path, ec);
  const int64_t mtime_ns = ec ? 0 : mtime.time_since_epoch().count();
  return fsize == index.file_size && mtime_ns == index.mtime_ns;
}

void AppController::invalidateCachedSessionIndex(const std::filesystem::path& log_path) const {
  if (log_path.empty()) return;
  const auto clean_path = compat::stripNativeLongPathPrefix(log_path);
  std::scoped_lock lk(session_index_cache_mu_);
  for (auto it = session_index_cache_.begin(); it != session_index_cache_.end(); ++it) {
    if (*it && (*it)->log_path == clean_path) {
      session_index_cache_.erase(it);
      return;
    }
  }
}

ProjectedSessionView AppController::projectSessionEvents(const std::vector<compat::SessionEvent>& events,
                                                         std::string session_id,
                                                         std::string workspace_utf8,
                                                         bool session_live,
                                                         bool include_trajectory,
                                                         bool skip_initial_system_prompt,
                                                         int max_materialized_turns) const {
  auto origin = resolveSessionOriginForId(session_id);
  auto hdr_preset = resolveHeaderPresetForId(session_id);
  const auto opts = makeOptsFromPrefs(liveProjectionPrefs(), std::move(session_id),
                                      std::move(workspace_utf8), tools_.get(), session_live,
                                      include_trajectory, skip_initial_system_prompt, max_materialized_turns,
                                      std::move(origin), std::move(hdr_preset));
  return SessionViewProjector::projectEvents(events, opts);
}

Result<SessionViewProjector::IndexedLoadResult> AppController::projectSessionLogFileIndexed(
    const std::filesystem::path& log_path,
    std::string session_id,
    std::string workspace_utf8,
    bool session_live,
    uint64_t expected_epoch,
    bool include_trajectory,
    int max_materialized_turns) const {
  auto origin = resolveSessionOriginForId(session_id);
  auto hdr_preset = resolveHeaderPresetForId(session_id);
  auto opts = makeOptsFromPrefs(liveProjectionPrefs(), std::move(session_id),
                                std::move(workspace_utf8), tools_.get(), session_live,
                                include_trajectory, false, max_materialized_turns,
                                std::move(origin), std::move(hdr_preset));
  auto should_cancel = [this, expected_epoch]() -> bool {
    return expected_epoch != 0 &&
           projection_epoch_.load(std::memory_order_acquire) != expected_epoch;
  };
  auto res = SessionViewProjector::projectIndexedLogFile(*session_store_, log_path, std::move(opts), should_cancel);
  if (!res) return res.error();
  if (res.value().index) {
    storeCachedSessionIndex(res.value().index);
  }
  return res;
}

Result<ProjectedSessionView> AppController::projectSessionLogFile(const std::filesystem::path& log_path,
                                                                  std::string session_id,
                                                                  std::string workspace_utf8,
                                                                  bool session_live,
                                                                  uint64_t expected_epoch,
                                                                  bool include_trajectory,
                                                                  int max_materialized_turns) const {
  auto res = projectSessionLogFileIndexed(log_path, std::move(session_id), std::move(workspace_utf8),
                                          session_live, expected_epoch, include_trajectory,
                                          max_materialized_turns);
  if (!res) return res.error();
  return std::move(res.value().view);
}

void AppController::loadTrajectoryInspectorDetailAsync(
    uint64_t seq,
    uint64_t result_seq,
    std::function<void(TrajectoryRowDetail)> on_done) {
  if (!on_done) return;
  auto self = shared_from_this();

  // 每条已提交事件在广播前均已持久化落盘，优先流式扫盘以避免对大历史内存事件表加锁或拷贝
  const auto log_path = active_log_path_;
  if (!log_path.empty() && session_store_) {
    pool_.post([self, log_path, seq, result_seq, on_done = std::move(on_done)]() mutable {
      TrajectoryRowDetail detail;
      const uint64_t max_seq = std::max(seq, result_seq);
      // 零 DOM 跳过无关历史行，仅对目标 seq / result_seq 解析 JSON，避免轨迹点选大日志卡顿
      (void)self->session_store_->scanSessionIndexed(
          log_path,
          [&](const compat::SessionEventEnvelope& env, std::string_view raw_line, uint32_t, int source_version) -> bool {
            if (env.seq == seq || (result_seq != 0 && env.seq == result_seq)) {
              if (auto parsed = compat::SessionStore::parseEventLine(raw_line, source_version)) {
                parsed.value().seq = env.seq;
                (void)TrajectoryProjector::collectRowDetail(parsed.value(), seq, result_seq, detail);
              }
            }
            return env.seq < max_seq;
          });
      self->postUi([on_done = std::move(on_done), detail = std::move(detail)]() mutable {
        on_done(std::move(detail));
      }, el::PostScope::Recompose);
    });
    return;
  }

  if (auto ag = findLiveAgentFor(active_session_id_)) {
    pool_.post([self, seq, result_seq, ag = std::move(ag), on_done = std::move(on_done)]() mutable {
      TrajectoryRowDetail detail;
      ag->withEventsRead([&](const std::vector<compat::SessionEvent>& evs) {
        for (const auto& ev : evs) {
          if (!TrajectoryProjector::collectRowDetail(ev, seq, result_seq, detail)) break;
        }
      });
      self->postUi([on_done = std::move(on_done), detail = std::move(detail)]() mutable {
        on_done(std::move(detail));
      }, el::PostScope::Recompose);
    });
    return;
  }

  on_done(TrajectoryRowDetail{});
}

bool AppController::isItemHiddenByFold(const ChatDisplayItem& item) const noexcept {
  if (item.parent_turn_process_id != 0) {
    const auto oit = collapsed_groups_.find(item.parent_turn_process_id);
    if (oit != collapsed_groups_.end() && oit->second) return true;
  }
  if (item.parent_group_id != 0) {
    const auto iit = collapsed_groups_.find(item.parent_group_id);
    if (iit != collapsed_groups_.end() && iit->second) return true;
  }
  return false;
}

namespace {

bool isDefaultExpandedToolItem(const ChatDisplayItem& it) {
  if (it.kind != ChatDisplayItem::Kind::ToolCall) return false;
  if (it.tool_variant == ToolVariant::Question) return true;
  return it.tool_has_plan_review;
}

}  // namespace

void AppController::resetChildrenUnderTurnProcess(uint64_t turn_process_id) {
  for (auto& child : active_items_) {
    if (child.parent_turn_process_id != turn_process_id) continue;
    user_collapsed_overrides_.erase(child.stable_id);
    if (child.kind == ChatDisplayItem::Kind::ProcessGroup) {
      if (!child.group_header_hidden) {
        child.collapsed = true;
        collapsed_groups_[child.stable_id] = true;
        ++child.revision;
      }
    } else if (child.kind == ChatDisplayItem::Kind::Reasoning ||
               child.kind == ChatDisplayItem::Kind::ToolCall ||
               child.kind == ChatDisplayItem::Kind::ContextInjection ||
               child.kind == ChatDisplayItem::Kind::SystemPrompt ||
               child.kind == ChatDisplayItem::Kind::ModelRetry) {
      const bool default_collapsed = !isDefaultExpandedToolItem(child);
      if (child.collapsed != default_collapsed) {
        child.collapsed = default_collapsed;
        ++child.revision;
      }
    }
  }
}

void AppController::applyProjectedSessionView(ProjectedSessionView&& view, uint64_t epoch) {
  // 单调投影代次守卫：丢弃在并发重投影中晚到达的过期快照，防止旧设置或旧事件覆写新状态
  if (epoch != 0) {
    if (epoch < applied_projection_epoch_) return;
    applied_projection_epoch_ = epoch;
  }

  // 记录变更前处于展开状态的 TurnProcess 与尚无 TurnProcess 的运行中轮次（供实时→完成自动收起联动复位内层展开态）
  std::unordered_set<uint64_t> prev_open_tps;
  std::unordered_set<int> prev_turns_with_tp;
  std::unordered_set<int> prev_turns_seen;
  for (const auto& old_it : active_items_) {
    if (old_it.turn > 0) prev_turns_seen.insert(old_it.turn);
    if (old_it.kind == ChatDisplayItem::Kind::TurnProcess) {
      prev_turns_with_tp.insert(old_it.turn);
      if (!old_it.collapsed) prev_open_tps.insert(old_it.stable_id);
    }
  }

  if (plugin_mgr_ && !active_session_id_.empty()) {
    auto& svcs = plugin_mgr_->services();
    if (auto tl = svcs.get<plugin::TimelineService>()) {
      tl->restoreSessionRecords(active_session_id_, view.plugin_records, view.turn_count > 0);
    }
    if (auto wt = svcs.get<plugin::WorktreeService>()) {
      wt->restoreSessionRecords(active_session_id_, view.plugin_records);
    }
    if (auto ac = svcs.get<plugin::ActionCardsService>()) {
      ac->restoreSessionRecords(active_session_id_, view.plugin_records);
    }
  }

  active_plugin_records_ = std::move(view.plugin_records);
  active_max_human_turn_ = view.max_human_turn;
  active_feedback_by_msg_id_ = std::move(view.feedback_by_msg_id);
  active_compaction_shadows_ = std::move(view.compaction_shadows);

  // 替换大历史视图时异步销毁旧容器，并走延迟防抖堆整理，避免 UI 卡顿与关键路径锁堆
  if (active_items_.size() >= 256) {
    auto old_items = std::make_shared<std::vector<ChatDisplayItem>>(std::move(active_items_));
    pool_.post([old_items = std::move(old_items)]() mutable {
      old_items.reset();
    });
    scheduleDeferredHeapTrim();
  }
  active_items_ = std::move(view.items);
  earlier_prompts_.clear();
  live_turn_prefix_.valid = false;
  const bool session_live = isSessionActivelyExecuting(active_session_id_);
  if (view.active_turn_start_ms > 0) {
    active_turn_start_ms_ = view.active_turn_start_ms;
  } else if (!session_live) {
    active_turn_start_ms_ = 0;
  }

  std::unordered_set<uint64_t> auto_folded_tps;
  bool needs_idle_reproject = false;
  for (auto& it : active_items_) {
    const bool locked_open =
        (it.kind == ChatDisplayItem::Kind::TurnProcess && !it.turn_foldable) ||
        (it.kind == ChatDisplayItem::Kind::ProcessGroup && it.group_header_hidden);
    if (!locked_open) {
      if (auto ov = user_collapsed_overrides_.find(it.stable_id); ov != user_collapsed_overrides_.end()) {
        it.collapsed = ov->second;
      }
    }
    if (it.kind == ChatDisplayItem::Kind::TurnProcess && it.collapsed) {
      const bool was_live_without_tp =
          prev_turns_seen.contains(it.turn) && !prev_turns_with_tp.contains(it.turn);
      if (prev_open_tps.contains(it.stable_id) || was_live_without_tp) {
        auto_folded_tps.insert(it.stable_id);
      }
    }
    if (!session_live) {
      if ((it.kind == ChatDisplayItem::Kind::ToolCall || it.kind == ChatDisplayItem::Kind::Command) &&
          !it.tool_done) {
        it.tool_done = true;
        it.interrupted = true;
      }
      if (it.kind == ChatDisplayItem::Kind::ProcessGroup && it.group_live) {
        it.group_live = false;
        it.group_live_detail.clear();
        needs_idle_reproject = true;
      }
      for (auto& sc : it.sub_calls) {
        if (sc.running) {
          sc.running = false;
          sc.interrupted = true;
        }
      }
    }
  }

  for (uint64_t tp_id : auto_folded_tps) {
    resetChildrenUnderTurnProcess(tp_id);
  }
  if (needs_idle_reproject && !active_log_path_.empty()) {
    reloadActiveSessionProjectionAsync();
  }

  collapsed_groups_.clear();
  for (const auto& it : active_items_) {
    if (it.kind == ChatDisplayItem::Kind::TurnProcess ||
        it.kind == ChatDisplayItem::Kind::ProcessGroup) {
      collapsed_groups_[it.stable_id] = it.collapsed;
    }
  }

  active_turn_nav_ = std::move(view.turn_nav_items);
  if (!session_live) {
    for (auto& nav : active_turn_nav_) nav.running = false;
  }
  active_todos_ = std::move(view.todos);
  active_goal_ = std::move(view.active_goal);
  active_environment_id_ = std::move(view.environment_id);
  active_environment_cwd_ = std::move(view.environment_cwd);
  // 同步会话级预设三态（Unrecorded/Recorded/Started）与侧边对话关联列表，导入或历史未锁定会话可于输入框内选定
  active_session_recorded_preset_ = view.recorded_preset.empty()
                                        ? std::nullopt
                                        : std::optional<std::string>(view.recorded_preset);
  active_session_preset_selectable_ = view.preset_selectable && !session_live;
  active_session_preset_id_ = !view.recorded_preset.empty()
                                  ? view.recorded_preset
                                  : defaultAgentPreset();
  active_side_conversation_ids_ = std::move(view.side_conversation_ids);
  if (!active_session_id_.empty() &&
      !pending_session_model_overrides_.contains(active_session_id_) &&
      !view.active_provider.empty() && !view.active_model.empty()) {
    llm::ModelSelection ps;
    ps.provider = view.active_provider;
    ps.model = view.active_model;
    ps.reasoning_effort = view.active_reasoning_effort;
    if (providers_) {
      if (auto mdef = providers_->findModelDefinition(ps.provider, ps.model)) {
        ps.max_tokens = mdef->max_tokens;
      }
    }
    active_session_model_selection_ = std::move(ps);
  }
  if (!active_session_id_.empty()) {
    if (auto pit = pending_session_plan_overrides_.find(active_session_id_);
        pit != pending_session_plan_overrides_.end()) {
      plan_mode_ = isPlanModeAllowed() ? pit->second : false;
    } else {
      plan_mode_ = isPlanModeAllowed() ? view.plan_mode : false;
    }
  } else {
    plan_mode_ = isPlanModeAllowed() ? view.plan_mode : false;
  }
  rebuildModelAndEffortOptions();
  if (!active_session_id_.empty() &&
      !pending_session_permission_overrides_.contains(active_session_id_)) {
    // 已有会话无权限事件时显式落定基线 workspace-write，不随全局默认权限漂移
    const std::string projected_perm =
        view.permission_preset.empty() ? std::string{"workspace-write"} : view.permission_preset;
    if (active_session_permission_mode_ != projected_perm) {
      active_session_permission_mode_ = projected_perm;
    }
    resolveActiveWorld();
  }
  if (conversation_tab_ == ConversationTab::Trajectory) {
    if (!view.trajectory_rows.empty()) {
      trajectory_rows_ = std::move(view.trajectory_rows);
    } else {
      loadActiveTrajectoryAsync();
    }
  } else if (!trajectory_rows_.empty()) {
    offloadTrajectoryRowsAsync();
  }
  active_spawned_subagents_ = std::move(view.spawned_subagents);
  if (!active_session_id_.empty()) {
    int running_sub = 0;
    for (auto& sp : active_spawned_subagents_) {
      if (sp.running && !session_live && !isSessionActivelyExecuting(sp.child_session_id)) {
        sp.running = false;
      }
      if (sp.running) ++running_sub;
    }
    for (auto& r : sessions_) {
      if (r.id == active_session_id_) {
        r.running_subagents = running_sub;
        break;
      }
    }
  }
  active_team_projection_ = std::move(view.agent_team);
  active_turn_count_ = view.turn_count;
  active_step_count_ = view.step_count;
  active_continuable_error_seq_ = view.continuable_error_seq;
  active_unloaded_turn_count_ = view.unloaded_turn_count;
  active_loaded_from_turn_ = view.loaded_from_turn;
  total_session_tokens_ = view.total_session_tokens;
  cache_hit_percent_ = view.cache_hit_percent;
  session_duration_ms_ = view.session_duration_ms;
  session_stats_ = view.stats;
  ++chat_view_generation_;
  if (conversation_tab_ == ConversationTab::Statistics) {
    ensureSessionStatsLoaded();
  } else if (!session_stats_table_.turns.empty()) {
    session_stats_table_ = SessionStatsTable{};
    stats_loaded_sid_.clear();
    stats_loaded_gen_ = 0;
    stats_loading_ = false;
    auto& th = liveStatsThrottle();
    if (th.owner == this) {
      th.sid.clear();
      th.last_dispatch_steady_ms = 0;
      th.deferred_retry_armed = false;
    }
  }

  int64_t ctx_win = view.reported_context_window > 0 ? view.reported_context_window : 128000;
  if (view.reported_context_window <= 0) {
    const auto cur_sel = activeModelSelection();
    if (auto mdef = providers_->findModelDefinition(cur_sel.provider, cur_sel.model)) {
      if (mdef->context_window > 0) ctx_win = mdef->context_window;
    }
  }
  context_meter_.estimated_tokens = view.estimated_context_tokens;
  context_meter_.context_window = ctx_win;
  context_meter_.breakdown = view.context_breakdown;
  context_meter_.percent = ctx_win > 0
                               ? static_cast<int>(std::min<int64_t>(100, (view.estimated_context_tokens * 100 + ctx_win / 2) / ctx_win))
                               : 0;
}

void AppController::captureLiveTurnPrefixSnapshot() {
  // 从历史中间发起新轮次时，使用完整的尾窗投影，防止在两段不连续历史之间拼接。
  live_turn_prefix_.valid = !hasLaterTurns();
  live_turn_prefix_.session_id = active_session_id_;
  live_turn_prefix_.item_count = active_items_.size();
  live_turn_prefix_.nav_count = active_turn_nav_.size();
  live_turn_prefix_.turn_count = active_turn_count_;
  live_turn_prefix_.step_count = active_step_count_;
  live_turn_prefix_.stats = session_stats_;
  live_turn_prefix_.duration_ms = session_duration_ms_;
}

void AppController::applyIncrementalTurnTailView(ProjectedSessionView&& tail_view,
                                                 uint64_t epoch,
                                                 bool finalize_turn) {
  if (epoch != 0) {
    if (epoch < applied_projection_epoch_) return;
    applied_projection_epoch_ = epoch;
  }

  // 若冻结前缀失效（如中途发生全量重载或切换会话），平滑回落至单次流式扫盘全量对齐
  if (!live_turn_prefix_.valid ||
      (!live_turn_prefix_.session_id.empty() && live_turn_prefix_.session_id != active_session_id_) ||
      live_turn_prefix_.item_count > active_items_.size() ||
      live_turn_prefix_.nav_count > active_turn_nav_.size()) {
    if (!active_log_path_.empty()) {
      reloadActiveSessionProjectionAsync();
    }
    return;
  }

  const size_t prefix_items = live_turn_prefix_.item_count;
  const size_t prefix_navs = live_turn_prefix_.nav_count;

  // 仅扫描当前活跃轮次的旧尾部切片，判断是否有 TurnProcess 从展开转为自动折叠
  std::unordered_set<uint64_t> prev_open_tps;
  std::unordered_set<int> prev_turns_with_tp;
  std::unordered_set<int> prev_turns_seen;
  for (size_t i = prefix_items; i < active_items_.size(); ++i) {
    const auto& old_it = active_items_[i];
    if (old_it.turn > 0) prev_turns_seen.insert(old_it.turn);
    if (old_it.kind == ChatDisplayItem::Kind::TurnProcess) {
      prev_turns_with_tp.insert(old_it.turn);
      if (!old_it.collapsed) prev_open_tps.insert(old_it.stable_id);
    }
    if (old_it.kind == ChatDisplayItem::Kind::TurnProcess ||
        old_it.kind == ChatDisplayItem::Kind::ProcessGroup) {
      collapsed_groups_.erase(old_it.stable_id);
    }
  }

  // 运行期 Timeline / ActionCards / Worktree 等插件服务已通过 EventBus 或工具自身增量更新，
  // 切勿用仅含本轮尾部的 tail_view.plugin_records 调用全量覆写式的 restoreSessionRecords，以免清空历史轮次状态。

  const bool session_live = isSessionActivelyExecuting(active_session_id_);
  if (tail_view.active_turn_start_ms > 0) {
    active_turn_start_ms_ = tail_view.active_turn_start_ms;
  } else if (!session_live) {
    active_turn_start_ms_ = 0;
  }

  std::unordered_set<uint64_t> auto_folded_tps;
  for (auto& it : tail_view.items) {
    const bool locked_open =
        (it.kind == ChatDisplayItem::Kind::TurnProcess && !it.turn_foldable) ||
        (it.kind == ChatDisplayItem::Kind::ProcessGroup && it.group_header_hidden);
    if (!locked_open) {
      if (auto ov = user_collapsed_overrides_.find(it.stable_id); ov != user_collapsed_overrides_.end()) {
        it.collapsed = ov->second;
      }
    }
    if (it.kind == ChatDisplayItem::Kind::TurnProcess && it.collapsed) {
      const bool was_live_without_tp =
          prev_turns_seen.contains(it.turn) && !prev_turns_with_tp.contains(it.turn);
      if (prev_open_tps.contains(it.stable_id) || was_live_without_tp) {
        auto_folded_tps.insert(it.stable_id);
      }
    }
    if (!session_live) {
      if ((it.kind == ChatDisplayItem::Kind::ToolCall || it.kind == ChatDisplayItem::Kind::Command) &&
          !it.tool_done) {
        it.tool_done = true;
        it.interrupted = true;
      }
      if (it.kind == ChatDisplayItem::Kind::ProcessGroup && it.group_live) {
        it.group_live = false;
        it.group_live_detail.clear();
      }
      for (auto& sc : it.sub_calls) {
        if (sc.running) {
          sc.running = false;
          sc.interrupted = true;
        }
      }
    }
  }

  active_items_.resize(prefix_items);
  active_items_.reserve(prefix_items + tail_view.items.size());
  for (auto& it : tail_view.items) {
    if (it.kind == ChatDisplayItem::Kind::TurnProcess ||
        it.kind == ChatDisplayItem::Kind::ProcessGroup) {
      collapsed_groups_[it.stable_id] = it.collapsed;
    }
    active_items_.push_back(std::move(it));
  }
  // 跳过旧前缀末尾可能紧邻的继承历史分隔线，清除原末轮 TurnTail 的 is_final_turn 避免双操作栏常显
  if (prefix_items > 0 && active_items_.size() > prefix_items) {
    size_t idx = prefix_items;
    while (idx > 0 && active_items_[idx - 1].kind == ChatDisplayItem::Kind::Divider) --idx;
    if (idx > 0 && active_items_[idx - 1].kind == ChatDisplayItem::Kind::TurnTail) {
      active_items_[idx - 1].is_final_turn = false;
    }
  }

  for (uint64_t tp_id : auto_folded_tps) {
    resetChildrenUnderTurnProcess(tp_id);
  }

  active_turn_nav_.resize(prefix_navs);
  for (auto& nav : tail_view.turn_nav_items) {
    nav.anchor_item_index += prefix_items;
    if (!session_live) nav.running = false;
    active_turn_nav_.push_back(std::move(nav));
  }

  if (!tail_view.todos.empty()) active_todos_ = std::move(tail_view.todos);
  if (tail_view.active_goal.has_value()) active_goal_ = std::move(tail_view.active_goal);
  if (!tail_view.environment_id.empty()) {
    active_environment_id_ = std::move(tail_view.environment_id);
    active_environment_cwd_ = std::move(tail_view.environment_cwd);
  }
  if (!tail_view.recorded_preset.empty()) {
    active_session_recorded_preset_ = tail_view.recorded_preset;
    active_session_preset_id_ = tail_view.recorded_preset;
  }
  if (!tail_view.preset_selectable || session_live) {
    active_session_preset_selectable_ = false;
  }
  for (const auto& sc_id : tail_view.side_conversation_ids) {
    if (std::find(active_side_conversation_ids_.begin(), active_side_conversation_ids_.end(), sc_id) ==
        active_side_conversation_ids_.end()) {
      active_side_conversation_ids_.push_back(sc_id);
    }
  }
  if (!tail_view.active_provider.empty() && !tail_view.active_model.empty() &&
      !pending_session_model_overrides_.contains(active_session_id_)) {
    llm::ModelSelection ps;
    ps.provider = tail_view.active_provider;
    ps.model = tail_view.active_model;
    ps.reasoning_effort = tail_view.active_reasoning_effort;
    if (providers_) {
      if (auto mdef = providers_->findModelDefinition(ps.provider, ps.model)) {
        ps.max_tokens = mdef->max_tokens;
      }
    }
    active_session_model_selection_ = std::move(ps);
    rebuildModelAndEffortOptions();
  }
  if (!tail_view.permission_preset.empty() &&
      !pending_session_permission_overrides_.contains(active_session_id_) &&
      active_session_permission_mode_ != tail_view.permission_preset) {
    active_session_permission_mode_ = tail_view.permission_preset;
    resolveActiveWorld();
  }
  for (auto& sp : tail_view.spawned_subagents) {
    if (sp.running && !session_live && !isSessionActivelyExecuting(sp.child_session_id)) {
      sp.running = false;
    }
    auto it = std::find_if(active_spawned_subagents_.begin(), active_spawned_subagents_.end(),
                           [&](const SubagentSpawnRecord& r) { return r.child_session_id == sp.child_session_id; });
    if (it != active_spawned_subagents_.end()) *it = std::move(sp);
    else active_spawned_subagents_.push_back(std::move(sp));
  }
  if (!active_session_id_.empty()) {
    int running_sub = 0;
    for (const auto& sp : active_spawned_subagents_) {
      if (sp.running) ++running_sub;
    }
    for (auto& r : sessions_) {
      if (r.id == active_session_id_) {
        r.running_subagents = running_sub;
        break;
      }
    }
  }
  if (tail_view.agent_team.enabled || !tail_view.agent_team.tasks.empty()) {
    active_team_projection_ = std::move(tail_view.agent_team);
  }

  // 将前缀统计与本轮增量统计叠加，避免重扫全部历史轮次
  SessionStatsSummary merged = live_turn_prefix_.stats;
  merged.llm_ms += tail_view.stats.llm_ms;
  merged.tool_ms += tail_view.stats.tool_ms;
  merged.ttft_ms += tail_view.stats.ttft_ms;
  merged.ttft_steps += tail_view.stats.ttft_steps;
  merged.decode_ms += tail_view.stats.decode_ms;
  merged.decode_tokens += tail_view.stats.decode_tokens;
  merged.uncached_input_tokens += tail_view.stats.uncached_input_tokens;
  merged.cache_read_tokens += tail_view.stats.cache_read_tokens;
  merged.cache_write_tokens += tail_view.stats.cache_write_tokens;
  merged.output_tokens += tail_view.stats.output_tokens;
  const int max_nav_turn = active_turn_nav_.empty() ? 0 : active_turn_nav_.back().turn;
  active_turn_count_ = std::max(live_turn_prefix_.turn_count + tail_view.turn_count, max_nav_turn);
  active_step_count_ = live_turn_prefix_.step_count + tail_view.step_count;
  // 仅当本轮增量确实产生新轮次或更新了续跑锚点时才覆写，防止未启动即取消（stop_before_start）误清上一轮续跑资格
  if (tail_view.turn_count > 0 || tail_view.continuable_error_seq != 0) {
    active_continuable_error_seq_ = tail_view.continuable_error_seq;
  }
  merged.turns = active_turn_count_;
  merged.steps = active_step_count_;
  session_stats_ = merged;

  const int64_t billed_in =
      merged.uncached_input_tokens + merged.cache_read_tokens + merged.cache_write_tokens;
  total_session_tokens_ = billed_in + merged.output_tokens;
  if (billed_in > 0) {
    cache_hit_percent_ = static_cast<int>(
        std::min<int64_t>(100, (merged.cache_read_tokens * 100 + billed_in / 2) / billed_in));
  }
  if (tail_view.session_duration_ms > 0) {
    session_duration_ms_ = live_turn_prefix_.duration_ms + tail_view.session_duration_ms;
  }

  if (tail_view.estimated_context_tokens > 0) {
    int64_t ctx_win = tail_view.reported_context_window > 0
                          ? tail_view.reported_context_window
                          : (context_meter_.context_window > 0 ? context_meter_.context_window : 128000);
    context_meter_.estimated_tokens = tail_view.estimated_context_tokens;
    context_meter_.context_window = ctx_win;
    if (tail_view.context_breakdown.system_tokens > 0) {
      context_meter_.breakdown.system_tokens = tail_view.context_breakdown.system_tokens;
    }
    if (tail_view.context_breakdown.tools_tokens > 0) {
      context_meter_.breakdown.tools_tokens = tail_view.context_breakdown.tools_tokens;
    }
    if (tail_view.context_breakdown.message_tokens > 0) {
      context_meter_.breakdown.message_tokens =
          std::max<int64_t>(0, tail_view.estimated_context_tokens -
                                   context_meter_.breakdown.system_tokens -
                                   context_meter_.breakdown.tools_tokens);
    }
    context_meter_.percent = ctx_win > 0
                                 ? static_cast<int>(std::min<int64_t>(100, (tail_view.estimated_context_tokens * 100 + ctx_win / 2) / ctx_win))
                                 : 0;
  }
  if ((active_session_title_.empty() || active_session_title_ == L"新会话" ||
       active_session_title_ == L"Untitled Session") &&
      !tail_view.title.empty() && tail_view.title != L"新会话" && tail_view.title != L"Untitled Session") {
    active_session_title_ = tail_view.title;
  }

  if (finalize_turn) {
    live_turn_prefix_.valid = false;
    active_max_human_turn_ = std::max(active_max_human_turn_, tail_view.max_human_turn);
    trimCompletedChatHistory();
    invalidateCachedTailView(active_session_id_);
    active_session_index_.reset();
  }
  if (conversation_tab_ == ConversationTab::Trajectory) {
    loadActiveTrajectoryAsync();
  }
  ++chat_view_generation_;
  if (conversation_tab_ == ConversationTab::Statistics) {
    if (finalize_turn) {
      // 回合结束时清除节流计时，确保最终统计数据立即刷新
      auto& th = liveStatsThrottle();
      if (th.owner == this) {
        th.last_dispatch_steady_ms = 0;
        th.deferred_retry_armed = false;
      }
    }
    ensureSessionStatsLoaded();
  }
}

void AppController::ensureSessionStatsLoaded() {
  auto& th = liveStatsThrottle();
  if (active_session_id_.empty()) {
    session_stats_table_ = SessionStatsTable{};
    stats_loaded_sid_.clear();
    stats_loaded_gen_ = 0;
    stats_loading_ = false;
    if (th.owner == this) {
      th.sid.clear();
      th.last_dispatch_steady_ms = 0;
      th.deferred_retry_armed = false;
    }
    return;
  }
  if (stats_loaded_sid_ == active_session_id_ && stats_loaded_gen_ == chat_view_generation_) {
    return;
  }

  const bool same_sid = (stats_loaded_sid_ == active_session_id_);
  const bool running = isSessionActivelyExecuting(active_session_id_);
  const int64_t now_ms = steadyNowMs();
  // 同一活跃会话流式输出期间按 500ms 节流统计刷新，并在尾部补齐一次延迟刷新；会话空闲或切页时立即刷新
  if (same_sid && running && th.owner == this && th.sid == active_session_id_ &&
      th.last_dispatch_steady_ms > 0) {
    const int64_t elapsed = now_ms - th.last_dispatch_steady_ms;
    if (elapsed >= 0 && elapsed < kLiveStatsThrottleMs) {
      if (!th.deferred_retry_armed) {
        th.deferred_retry_armed = true;
        const double delay_sec = static_cast<double>(kLiveStatsThrottleMs - elapsed + 10) / 1000.0;
        auto self = shared_from_this();
        std::string sid_copy = active_session_id_;
        el::postDelayed(delay_sec, [self, sid_copy = std::move(sid_copy)]() {
          if (!self->ui_alive_->load(std::memory_order_acquire)) return;
          auto& state = liveStatsThrottle();
          if (state.owner == self.get()) state.deferred_retry_armed = false;
          if (self->conversation_tab_ == ConversationTab::Statistics &&
              self->active_session_id_ == sid_copy) {
            self->ensureSessionStatsLoaded();
          }
        });
      }
      return;
    }
  }

  // 切换至新会话时先清空上一会话的旧统计表，避免首帧闪现旧数据
  if (!same_sid) {
    session_stats_table_ = SessionStatsTable{};
  }
  th.owner = this;
  th.sid = active_session_id_;
  th.last_dispatch_steady_ms = now_ms;
  th.deferred_retry_armed = false;

  stats_loaded_sid_ = active_session_id_;
  stats_loaded_gen_ = chat_view_generation_;
  stats_loading_ = true;
  const uint64_t req_gen = ++stats_load_gen_;

  const std::string sid = active_session_id_;
  const std::filesystem::path log_path = active_log_path_;
  const auto ag = findLiveAgentFor(sid);
  auto self = shared_from_this();
  pool_.post([self, req_gen, sid, log_path, ag]() mutable {
    std::vector<compat::SessionEvent> evs;
    bool loaded_from_live = false;
    // 活跃会话优先读取内存事件快照，避免流式期间反复解压磁盘日志
    if (ag) {
      if (auto snap = ag->tryEventsSnapshot(); snap) {
        evs = std::move(snap.value());
        loaded_from_live = true;
      }
    }
    if (!loaded_from_live && !log_path.empty() && self->session_store_) {
      if (auto loaded = self->session_store_->readSession(log_path); loaded) {
        evs = std::move(loaded.value().events);
      }
    }
    SessionStatsTable table = projectSessionStatsTable(evs);
    self->postUi([self, req_gen, loaded_sid = std::move(sid), table = std::move(table)]() mutable {
      if (self->stats_load_gen_ != req_gen || self->active_session_id_ != loaded_sid) return;
      self->session_stats_table_ = std::move(table);
      self->stats_loading_ = false;
    }, el::PostScope::Recompose);
  });
}

void AppController::offloadTrajectoryRowsAsync() {
  ++trajectory_load_gen_;
  trajectory_loading_ = false;
  if (trajectory_rows_.empty()) return;
  auto old_traj = std::make_shared<std::vector<TrajectoryRow>>(std::move(trajectory_rows_));
  trajectory_rows_.clear();
  pool_.post([old_traj = std::move(old_traj)]() mutable {
    old_traj.reset();
  });
  scheduleDeferredHeapTrim();
}

void AppController::loadActiveTrajectoryAsync() {
  if (active_session_id_.empty()) return;
  const uint64_t gen = ++trajectory_load_gen_;
  const std::string sid = active_session_id_;
  const std::string ws_utf8 = utf::wideToUtf8(active_workspace_w_);
  const auto path = active_log_path_;
  const bool live_now = isSessionActivelyExecuting(sid);
  if (path.empty()) return;
  trajectory_loading_ = true;

  auto self = shared_from_this();
  pool_.post([self, gen, sid, ws_utf8, path, live_now]() mutable {
    // 轨迹页只消费 trajectory_rows，限制展示窗口为 1 轮以避免临时物化全部历史聊天气泡
    auto res = self->projectSessionLogFile(path, sid, ws_utf8, live_now, 0, /*include_trajectory=*/true, 1);
    std::vector<TrajectoryRow> rows;
    if (res) {
      rows = std::move(res.value().trajectory_rows);
      res.value().items.clear();
      res.value().items.shrink_to_fit();
    }
    self->postUi([self, gen, sid, rows = std::move(rows)]() mutable {
      if (self->trajectory_load_gen_ != gen || self->active_session_id_ != sid ||
          self->conversation_tab_ != ConversationTab::Trajectory) {
        return;
      }
      self->trajectory_loading_ = false;
      self->trajectory_rows_ = std::move(rows);
      self->scheduleDeferredHeapTrim();
    }, el::PostScope::Recompose);
  });
}

void AppController::rebuildDisplayItemsFromEvents(const std::vector<compat::SessionEvent>& events) {
  const uint64_t ep = nextProjectionEpoch();
  const bool live = isSessionActivelyExecuting(active_session_id_);
  const bool want_traj = (conversation_tab_ == ConversationTab::Trajectory);
  applyProjectedSessionView(
      projectSessionEvents(events, active_session_id_, utf::wideToUtf8(active_workspace_w_), live, want_traj), ep);
}

void AppController::reloadActiveSessionProjectionAsync() {
  if (active_session_id_.empty()) return;
  const auto sid = active_session_id_;
  const std::string ws_utf8 = utf::wideToUtf8(active_workspace_w_);
  const uint64_t ep = nextProjectionEpoch();
  const bool live_now = isAgentRunning();
  const bool want_traj = (conversation_tab_ == ConversationTab::Trajectory);
  const bool returning_to_latest = hasLaterTurns();
  if (returning_to_latest) {
    active_history_window_turns_ = kDefaultHistoryWindowTurns;
    session_scroll_memory_.erase(sid);
  }
  const int window_turns = active_history_window_turns_;
  auto self = shared_from_this();

  // 优先单遍索引流式投影：事件广播前已持久化落盘，同时刷新 SessionLogIndex 供后续按页前插
  if (!active_log_path_.empty()) {
    invalidateCachedTailView(sid);
    const auto path = active_log_path_;
    pool_.post([self, path, sid, ws_utf8, ep, live_now, want_traj, window_turns, returning_to_latest]() mutable {
      auto res = self->projectSessionLogFileIndexed(path, sid, ws_utf8, live_now, ep, want_traj, window_turns);
      if (!res) return;
      self->postUi([self, sid, ep, returning_to_latest, loaded = std::move(res.value())]() mutable {
        if (self->active_session_id_ != sid) return;
        if (ep < self->applied_projection_epoch_) return;
        // 同会话返回尾窗时保留曾加载过的提问；切换会话仍由首次投影清空历史。
        const int first = loaded.view.loaded_from_turn;
        auto prompts = std::move(self->earlier_prompts_);
        std::erase_if(prompts, [first](const auto& entry) { return entry.first >= first; });
        for (const auto& item : self->active_items_) {
          if (item.turn < first && !item.body.empty() &&
              (item.kind == ChatDisplayItem::Kind::User || item.kind == ChatDisplayItem::Kind::Steering))
            prompts.emplace_back(item.turn, item.body);
        }
        std::stable_sort(prompts.begin(), prompts.end(), [](const auto& a, const auto& b) {
          return a.first < b.first;
        });
        self->active_session_index_ = std::move(loaded.index);
        self->applyProjectedSessionView(std::move(loaded.view), ep);
        self->earlier_prompts_ = std::move(prompts);
        // 从历史中间页返回最新尾窗后触发平滑贴底，避免停留在中段滚动位点
        if (returning_to_latest && !self->hasLaterTurns()) {
          self->session_scroll_memory_.erase(sid);
          ++self->user_submit_seq_;
        }
      }, el::PostScope::Recompose);
    });
    return;
  }

  if (live_now) {
    auto ag = findLiveAgentFor(sid);
    if (!ag) return;
    pool_.post([self, sid, ws_utf8, ep, want_traj, window_turns, returning_to_latest, ag = std::move(ag)]() mutable {
      auto view = ag->withEventsRead([&](const std::vector<compat::SessionEvent>& evs) {
        return self->projectSessionEvents(evs, sid, ws_utf8, true, want_traj, false, window_turns);
      });
      self->postUi([self, sid, ep, returning_to_latest, view = std::move(view)]() mutable {
        if (self->active_session_id_ != sid) return;
        self->applyProjectedSessionView(std::move(view), ep);
        if (returning_to_latest && !self->hasLaterTurns()) {
          self->session_scroll_memory_.erase(sid);
          ++self->user_submit_seq_;
        }
      }, el::PostScope::Recompose);
    });
  }
}

void AppController::prependProjectedHistorySlice(SessionViewProjector::TurnRangeSlice&& slice,
                                                 int from_turn,
                                                 int to_turn,
                                                 int focus_target_turn) {
  const bool forward = from_turn > active_loaded_from_turn_;
  const auto last = std::find_if(active_turn_nav_.rbegin(), active_turn_nav_.rend(),
                                 [](const auto& nav) { return nav.loaded; });
  const bool adjacent = to_turn == active_loaded_from_turn_ - 1 ||
                        (last != active_turn_nav_.rend() && from_turn == last->turn + 1);
  const bool seek = focus_target_turn > 0 && !adjacent;
  if (slice.items.empty() || (focus_target_turn && !slice.turn_anchor_offsets.contains(focus_target_turn))) return;
  if (seek) {
    // 远距离跳转只保留目标页；跳转前先回收旧页，避免生成不连续的导航。
    trimHistoryPage(forward, 0, 0);
  }
  const size_t previous = active_items_.size();
  const size_t added = slice.items.size();
  if (added > 0) {
    // 本页提问重新进入展示窗口，输入框直接从展示项提取，避免上下键重复显示。
    std::erase_if(earlier_prompts_, [from_turn, to_turn](const auto& entry) {
      return entry.first >= from_turn && entry.first <= to_turn;
    });
    // 继承用户已有的折叠覆盖并将新增历史轮的过程容器登记到 collapsed_groups_，不触碰已有尾部节点
    for (auto& it : slice.items) {
      const bool locked_open =
          (it.kind == ChatDisplayItem::Kind::TurnProcess && !it.turn_foldable) ||
          (it.kind == ChatDisplayItem::Kind::ProcessGroup && it.group_header_hidden);
      if (!locked_open) {
        if (auto ov = user_collapsed_overrides_.find(it.stable_id); ov != user_collapsed_overrides_.end()) {
          it.collapsed = ov->second;
        }
      }
      if ((it.kind == ChatDisplayItem::Kind::ToolCall || it.kind == ChatDisplayItem::Kind::Command) &&
          !it.tool_done) {
        it.tool_done = true;
        it.interrupted = true;
      }
      if (it.kind == ChatDisplayItem::Kind::ProcessGroup && it.group_live) {
        it.group_live = false;
        it.group_live_detail.clear();
      }
      for (auto& sc : it.sub_calls) {
        if (sc.running) {
          sc.running = false;
          sc.interrupted = true;
        }
      }
      if (it.kind == ChatDisplayItem::Kind::TurnProcess ||
          it.kind == ChatDisplayItem::Kind::ProcessGroup) {
        collapsed_groups_[it.stable_id] = it.collapsed;
      }
    }

    auto& head = forward ? active_items_ : slice.items;
    auto& tail = forward ? slice.items : active_items_;
    head.reserve(added + previous);
    for (auto& item : tail) head.push_back(std::move(item));
    if (!forward) active_items_ = std::move(slice.items);
  }

  int first_loaded = INT_MAX;
  for (auto& nav : active_turn_nav_) {
    if (nav.loaded) {
      if (!forward) nav.anchor_item_index += added;
      first_loaded = std::min(first_loaded, nav.turn);
    } else if (nav.turn >= from_turn && nav.turn <= to_turn) {
      if (auto ait = slice.turn_anchor_offsets.find(nav.turn); ait != slice.turn_anchor_offsets.end()) {
        nav.loaded = true;
        nav.anchor_item_index = ait->second + (forward ? previous : 0);
        nav.running = false;
        first_loaded = std::min(first_loaded, nav.turn);
      }
    }
  }
  active_loaded_from_turn_ = (first_loaded == INT_MAX) ? std::min(active_loaded_from_turn_, from_turn) : first_loaded;
  // 仅统计早于当前窗口起点的未加载轮次，防止后续未加载轮次被误计入顶部“更早轮次”计数
  active_unloaded_turn_count_ = static_cast<int>(std::count_if(
      active_turn_nav_.begin(), active_turn_nav_.end(), [this](const auto& nav) {
        return !nav.loaded && nav.turn < active_loaded_from_turn_;
      }));
  if (added && !live_turn_prefix_.valid && !isSessionActivelyExecuting(active_session_id_))
    trimHistoryPage(forward, from_turn, to_turn);

  // 若当前会话正在流式输出，仅平移冻结历史前缀项数，保持运行期增量通道不退化
  if (!forward && live_turn_prefix_.valid && live_turn_prefix_.session_id == active_session_id_) {
    live_turn_prefix_.item_count += added;
  }
  ++chat_view_generation_;

  if (focus_target_turn > 0) {
    for (const auto& nav : active_turn_nav_) {
      if (nav.turn == focus_target_turn && nav.loaded && nav.anchor_item_index < active_items_.size()) {
        setFocusedChatNodeId(active_items_[nav.anchor_item_index].stable_id, /*instant=*/false);
        break;
      }
    }
  }
}

namespace {

struct EarlierPageRange {
  int from_turn = 1;
  int picked_turns = 0;
};

// 按单页轮数/原始字节/事件数三重预算反推本次增量前插的起始轮次，供按钮文案与实际加载共用
EarlierPageRange computeEarlierPageRange(const compat::SessionLogIndex& index,
                                         int to_turn,
                                         int max_turns) noexcept {
  EarlierPageRange out{to_turn, 0};
  if (to_turn < 1 || index.turns.empty()) return out;
  if (max_turns <= 0) {
    out.from_turn = 1;
    for (const auto& t : index.turns) {
      if (t.turn <= to_turn) ++out.picked_turns;
    }
    return out;
  }

  constexpr size_t kPageByteBudget = 1536u * 1024u;
  constexpr size_t kPageEventBudget = 600u;
  size_t acc_bytes = 0;
  size_t acc_events = 0;
  for (auto it = index.turns.rbegin(); it != index.turns.rend(); ++it) {
    if (it->turn > to_turn) continue;
    if (out.picked_turns > 0 &&
        (out.picked_turns >= max_turns ||
         acc_bytes + it->raw_bytes > kPageByteBudget ||
         acc_events + it->event_count > kPageEventBudget)) {
      break;
    }
    out.from_turn = it->turn;
    ++out.picked_turns;
    acc_bytes += it->raw_bytes;
    acc_events += it->event_count;
  }
  return out;
}

}  // namespace

void AppController::loadEarlierTurnRangeAsync(int page_turns,
                                              int to_turn,
                                              uint64_t preserve_anchor_stable_id,
                                              int focus_target_turn) {
  const bool live_now = isSessionActivelyExecuting(active_session_id_);
  auto idx = active_session_index_;
  if (idx && !isSessionIndexFresh(*idx, active_log_path_, live_now)) {
    active_session_index_.reset();
    idx.reset();
  }
  if (!idx) idx = findCachedSessionIndex(active_log_path_);
  loading_older_turns_ = true;
  const std::string sid = active_session_id_;
  const auto path = active_log_path_;
  const std::string ws_utf8 = utf::wideToUtf8(active_workspace_w_);
  const uint64_t switch_seq = session_switch_seq_;
  const uint64_t expected_epoch = applied_projection_epoch_;
  const auto last = std::find_if(active_turn_nav_.rbegin(), active_turn_nav_.rend(),
                                 [](const auto& nav) { return nav.loaded; });
  const int last_turn = last == active_turn_nav_.rend() ? 0 : last->turn;
  const bool later = focus_target_turn > last_turn && last_turn > 0;
  const bool seek = focus_target_turn > 0 && !live_now && !live_turn_prefix_.valid;
  const int first_turn = active_loaded_from_turn_;
  const auto prefs = liveProjectionPrefs();
  const int max_human = active_max_human_turn_;
  auto feedback_copy = active_feedback_by_msg_id_;
  auto compactions_copy = active_compaction_shadows_;
  const auto origin_copy = active_session_origin_;
  const auto hdr_preset_copy = resolveHeaderPresetForId(sid);
  notifyUiChanged();

  auto self = shared_from_this();
  pool_.post([self, idx = std::move(idx), path, sid, ws_utf8, switch_seq, expected_epoch, prefs, seek, first_turn, last_turn, later,
              max_human, feedback_copy = std::move(feedback_copy),
              compactions_copy = std::move(compactions_copy), origin_copy, hdr_preset_copy, page_turns, to_turn,
              preserve_anchor_stable_id, focus_target_turn]() mutable {
    // 增量轮次落盘后旧索引已过期。用户首次上翻时才在后台重建索引，
    // 按真实轮次边界前插，避免再次套用首屏预算而读不到更早的消息。
    if (!idx) {
      auto rebuilt = self->session_store_->scanSessionIndexed(path, {});
      if (!rebuilt) {
        self->postUi([self, sid, switch_seq, error = utf::utf8ToWide(rebuilt.error().message)] {
          if (self->active_session_id_ != sid || self->session_switch_seq_ != switch_seq) return;
          self->loading_older_turns_ = false;
          self->showSidebarToast(error, ToastTone::Warning);
        }, el::PostScope::Recompose);
        return;
      }
      idx = std::move(rebuilt.value());
      self->storeCachedSessionIndex(idx);
    }
    int from_turn = 1;
    // 近距离跳转只补齐缺失范围，保留相邻尾页。运行期不丢弃正在更新的前缀。
    if (focus_target_turn && !later && focus_target_turn < first_turn &&
        computeEarlierPageRange(*idx, first_turn - 1, 8).from_turn <= focus_target_turn) {
      from_turn = focus_target_turn;
      to_turn = first_turn - 1;
    } else if (later && !seek) {
      from_turn = last_turn + 1;
      to_turn = focus_target_turn;
    } else if (seek || page_turns < 0) {
      // 定点跳转和向后翻页共用同一预算，超长单轮必须保留完整。
      from_turn = seek ? focus_target_turn : to_turn;
      to_turn = from_turn;
      size_t bytes = 0, events = 0;
      int count = 0;
      for (const auto& turn : idx->turns) {
        if (turn.turn < from_turn) continue;
        if (count && (count >= 8 || bytes + turn.raw_bytes > 1536u * 1024u ||
                      events + turn.event_count > 600)) break;
        to_turn = turn.turn;
        bytes += turn.raw_bytes;
        events += turn.event_count;
        ++count;
      }
    } else {
      from_turn = focus_target_turn > 0 ? std::max(1, focus_target_turn - 2)
                                        : computeEarlierPageRange(*idx, to_turn, page_turns).from_turn;
    }
    auto opts = makeOptsFromPrefs(prefs, sid, ws_utf8, self->tools_.get(), false, false, from_turn > 1, 0,
                                  origin_copy, hdr_preset_copy);
    opts.forced_max_human_turn = max_human;
    opts.preset_feedback_by_msg_id = &feedback_copy;
    opts.preset_compaction_shadows = &compactions_copy;
    auto res = SessionViewProjector::projectTurnRangeFromIndex(
        *self->session_store_, *idx, from_turn, to_turn, std::move(opts));
    self->postUi([self, path, sid, switch_seq, expected_epoch, from_turn, to_turn, idx, seek,
                  preserve_anchor_stable_id, focus_target_turn, res = std::move(res)]() mutable {
      // 同时校验会话 ID、切换序号与投影代次，防止并发重载/切换偏好后把旧切片错误前插到新视图
      if (self->active_session_id_ != sid || self->session_switch_seq_ != switch_seq) return;
      self->loading_older_turns_ = false;
      if (self->applied_projection_epoch_ != expected_epoch ||
          (seek != (focus_target_turn > 0 && !self->live_turn_prefix_.valid && !self->isSessionActivelyExecuting(sid)))) return;
      if (!res) {
        // 日志变化时废弃失效索引，保留当前窗口，避免失败后意外展开整份历史。
        self->active_session_index_.reset();
        self->invalidateCachedSessionIndex(path);
        self->showSidebarToast(utf::utf8ToWide(res.error().message), ToastTone::Warning);
        return;
      }
      self->active_session_index_ = std::move(idx);
      self->prependProjectedHistorySlice(std::move(res.value()), from_turn, to_turn, focus_target_turn);
    }, el::PostScope::Recompose);
  });
}

void AppController::expandHistoryWindowAsync(int next_window,
                                             uint64_t preserve_anchor_stable_id,
                                             int focus_target_turn) {
  active_history_window_turns_ = next_window;
  loading_older_turns_ = true;
  const std::string sid = active_session_id_;
  const std::string ws_utf8 = utf::wideToUtf8(active_workspace_w_);
  const auto path = active_log_path_;
  const uint64_t ep = nextProjectionEpoch();
  const bool live_now = isSessionActivelyExecuting(sid);
  const bool want_traj = (conversation_tab_ == ConversationTab::Trajectory);
  notifyUiChanged();

  auto self = shared_from_this();
  pool_.post([self, path, sid, ws_utf8, ep, live_now, want_traj, next_window,
              preserve_anchor_stable_id, focus_target_turn]() mutable {
    auto res = self->projectSessionLogFileIndexed(path, sid, ws_utf8, live_now, ep, want_traj, next_window);
    self->postUi([self, sid, ep, preserve_anchor_stable_id, focus_target_turn, res = std::move(res)]() mutable {
      if (self->active_session_id_ != sid) return;
      self->loading_older_turns_ = false;
      if (!res || ep < self->applied_projection_epoch_) {
        self->notifyUiChanged();
        return;
      }
      self->active_session_index_ = std::move(res.value().index);
      // 运行中扩窗前保留冻结前缀统计，应用视图后按运行轮边界精确重建前缀，避免续跑退化回全盘重扫
      const LiveTurnPrefixSnapshot prev_prefix = self->live_turn_prefix_;
      const bool keep_live_prefix =
          prev_prefix.valid && prev_prefix.session_id == sid && self->isSessionActivelyExecuting(sid);

      self->applyProjectedSessionView(std::move(res.value().view), ep);

      if (keep_live_prefix) {
        const int running_turn = (!self->active_turn_nav_.empty() && self->active_turn_nav_.back().running)
                                     ? self->active_turn_nav_.back().turn
                                     : (prev_prefix.turn_count + 1);
        size_t prefix_items = self->active_items_.size();
        for (size_t i = 0; i < self->active_items_.size(); ++i) {
          if (self->active_items_[i].turn >= running_turn) {
            prefix_items = i;
            break;
          }
        }
        size_t prefix_navs = 0;
        for (const auto& nav : self->active_turn_nav_) {
          if (nav.turn < running_turn) ++prefix_navs;
        }
        self->live_turn_prefix_ = prev_prefix;
        self->live_turn_prefix_.item_count = prefix_items;
        self->live_turn_prefix_.nav_count = prefix_navs;
      }

      if (focus_target_turn > 0) {
        for (const auto& nav : self->active_turn_nav_) {
          if (nav.turn == focus_target_turn && nav.loaded && nav.anchor_item_index < self->active_items_.size()) {
            self->setFocusedChatNodeId(self->active_items_[nav.anchor_item_index].stable_id, /*instant=*/false);
            break;
          }
        }
      } else if (preserve_anchor_stable_id != 0) {
        self->setFocusedChatNodeId(preserve_anchor_stable_id, /*instant=*/true);
      }
    }, el::PostScope::Recompose);
  });
}

int AppController::nextEarlierBatchTurnCount(int max_turns) const noexcept {
  if (active_unloaded_turn_count_ <= 0) return 0;
  const int fallback = (max_turns > 0) ? std::min(active_unloaded_turn_count_, max_turns)
                                       : active_unloaded_turn_count_;
  const int to_turn = active_loaded_from_turn_ - 1;
  if (!active_session_index_ || active_session_index_->turns.empty() || to_turn < 1) {
    return fallback;
  }
  const auto page = computeEarlierPageRange(*active_session_index_, to_turn, max_turns);
  return (page.picked_turns > 0) ? std::min(page.picked_turns, active_unloaded_turn_count_) : fallback;
}

void AppController::loadEarlierTurns(int extra_turns, uint64_t preserve_anchor_stable_id) {
  if (loading_older_turns_ || active_unloaded_turn_count_ <= 0 ||
      active_session_id_.empty() || active_log_path_.empty()) {
    return;
  }

  if (active_loaded_from_turn_ > 1) {
    loadEarlierTurnRangeAsync(extra_turns, active_loaded_from_turn_ - 1, preserve_anchor_stable_id, 0);
  }
}

void AppController::loadEarlierTurnsToTurn(int target_turn) {
  if (loading_older_turns_ || active_session_id_.empty() || active_log_path_.empty() || target_turn <= 0) {
    return;
  }
  if (target_turn >= active_loaded_from_turn_) {
    for (const auto& nav : active_turn_nav_) {
      if (nav.turn == target_turn && nav.loaded && nav.anchor_item_index < active_items_.size()) {
        setFocusedChatNodeId(active_items_[nav.anchor_item_index].stable_id, /*instant=*/false);
        return;
      }
    }
  }

  loadEarlierTurnRangeAsync(0, active_loaded_from_turn_ - 1, 0, target_turn);
}

void AppController::toggleItemCollapsed(uint64_t stable_id) {
  bool toggled = false;
  bool collapsed_turn_process = false;
  for (auto& item : active_items_) {
    if (item.stable_id == stable_id) {
      if (item.kind == ChatDisplayItem::Kind::TurnProcess && !item.turn_foldable) return;
      if (item.kind == ChatDisplayItem::Kind::ProcessGroup && item.group_header_hidden) return;
      item.collapsed = !item.collapsed;
      user_collapsed_overrides_[stable_id] = item.collapsed;
      if (item.kind == ChatDisplayItem::Kind::TurnProcess ||
          item.kind == ChatDisplayItem::Kind::ProcessGroup) {
        collapsed_groups_[stable_id] = item.collapsed;
      }
      collapsed_turn_process = (item.kind == ChatDisplayItem::Kind::TurnProcess && item.collapsed);
      ++item.revision;
      toggled = true;
      break;
    }
  }
  if (!toggled) return;

  if (collapsed_turn_process) {
    resetChildrenUnderTurnProcess(stable_id);
  }
  ++chat_view_generation_;
  notifyUiChanged();
}

void AppController::setItemCollapsed(uint64_t stable_id, bool collapsed) {
  bool changed = false;
  bool collapsed_turn_process = false;
  for (auto& item : active_items_) {
    if (item.stable_id == stable_id) {
      if (item.kind == ChatDisplayItem::Kind::TurnProcess && !item.turn_foldable) return;
      if (item.kind == ChatDisplayItem::Kind::ProcessGroup && item.group_header_hidden) return;
      item.collapsed = collapsed;
      user_collapsed_overrides_[stable_id] = collapsed;
      if (item.kind == ChatDisplayItem::Kind::TurnProcess ||
          item.kind == ChatDisplayItem::Kind::ProcessGroup) {
        collapsed_groups_[stable_id] = collapsed;
      }
      collapsed_turn_process = (item.kind == ChatDisplayItem::Kind::TurnProcess && collapsed);
      ++item.revision;
      changed = true;
      break;
    }
  }
  if (!changed) return;
  if (collapsed_turn_process) {
    resetChildrenUnderTurnProcess(stable_id);
  }
  ++chat_view_generation_;
  notifyUiChanged();
}

bool AppController::hasUserCollapsedOverride(uint64_t stable_id) const {
  return user_collapsed_overrides_.find(stable_id) != user_collapsed_overrides_.end();
}

MarkdownImageCache& AppController::markdownImageCache() {
  if (!md_image_cache_) {
    md_image_cache_ = std::make_unique<MarkdownImageCache>();
  }
  return *md_image_cache_;
}

void AppController::markSettledJobsCleared(const std::string& session_id,
                                           const std::vector<std::string>& job_ids) {
  auto& set = cleared_settled_jobs_[session_id];
  for (const auto& id : job_ids) {
    if (!id.empty()) set.insert(id);
  }
  notifyUiChanged();
}

bool AppController::isSettledJobCleared(const std::string& session_id,
                                        const std::string& job_id) const {
  auto it = cleared_settled_jobs_.find(session_id);
  return it != cleared_settled_jobs_.end() && it->second.contains(job_id);
}

void AppController::foldPreviousTurnsForNextInput() {
  // 下次有新消息时收起：发送瞬间即时折起上一轮延迟展开的 TurnProcess，并将 detailed 模式下平铺的上一轮转为历史分组
  if (config_.step_collapse_timing != "next_input" || config_.step_display_mode == "verbose") return;

  std::unordered_set<uint64_t> folded_tps;
  for (auto& it : active_items_) {
    if (it.kind == ChatDisplayItem::Kind::TurnProcess && it.turn_foldable &&
        !it.collapsed && !user_collapsed_overrides_.contains(it.stable_id)) {
      it.collapsed = true;
      collapsed_groups_[it.stable_id] = true;
      folded_tps.insert(it.stable_id);
      ++it.revision;
    }
  }

  const bool is_detailed = (config_.step_display_mode == "detailed");
  for (auto& it : active_items_) {
    const bool under_folded_tp = folded_tps.contains(it.parent_turn_process_id);
    if (it.kind == ChatDisplayItem::Kind::ProcessGroup && (under_folded_tp || (is_detailed && it.group_header_hidden))) {
      it.group_header_hidden = false;
      it.bounded_scroll_when_expanded = true;
      it.collapsed = true;
      collapsed_groups_[it.stable_id] = true;
      user_collapsed_overrides_.erase(it.stable_id);
      ++it.revision;
    } else if (under_folded_tp &&
               (it.kind == ChatDisplayItem::Kind::Reasoning ||
                it.kind == ChatDisplayItem::Kind::ToolCall ||
                it.kind == ChatDisplayItem::Kind::ContextInjection ||
                it.kind == ChatDisplayItem::Kind::ModelRetry)) {
      user_collapsed_overrides_.erase(it.stable_id);
      const bool default_collapsed = !isDefaultExpandedToolItem(it);
      if (it.collapsed != default_collapsed) {
        it.collapsed = default_collapsed;
        ++it.revision;
      }
    }
  }
}

void AppController::setLanguage(std::string lang) {
  config_.language = std::move(lang);
  I18nCatalog::shared().configure(dsh_home_, config_.language);
  syncLiveProjectionPrefs();
  dock_state_.setEnglish(isEnglish());
  rebuildModelAndEffortOptions();
  rebuildWorkspaceGroups(known_workspaces_);
  reloadActiveSessionProjectionAsync();
  if (ui_plugin_host_) ui_plugin_host_->notifyUiContextChanged();
  notifyUiChanged();
  persistConfigAsync();
}

void AppController::setFontSize(std::string sz) {
  config_.font_size = std::move(sz);
  notifyUiChanged();
  persistConfigAsync();
}

void AppController::setTextFontSize(int px) {
  config_.font_size = std::to_string(std::clamp(px, 10, 22));
  notifyUiChanged();
  persistConfigAsync();
}

void AppController::setCodeFontSize(int px) {
  config_.code_font_size = std::clamp(px, 10, 16);
  notifyUiChanged();
  persistConfigAsync();
}

void AppController::setTerminalFontSize(int px) {
  config_.terminal_font_size = std::clamp(px, 10, 20);
  notifyUiChanged();
  persistConfigAsync();
}

void AppController::adjustFontSize(int delta) {
  // Ctrl+= / Ctrl+- 仅调整正文字号，不影响代码与终端字号
  config_.font_size = std::to_string(std::clamp(textFontSizePx() + delta, 10, 22));
  notifyUiChanged();
  persistConfigAsync();
}

void AppController::setTextFontFamily(std::string family_list) {
  config_.text_font_family = normalizeFontFamilyList(family_list);
  applyDshThemeTokens(config_.dark_theme, config_.text_font_family, config_.code_font_family);
  notifyUiChanged();
  persistConfigAsync();
}

void AppController::setCodeFontFamily(std::string family_list) {
  config_.code_font_family = normalizeFontFamilyList(family_list);
  applyDshThemeTokens(config_.dark_theme, config_.text_font_family, config_.code_font_family);
  notifyUiChanged();
  persistConfigAsync();
}

void AppController::setTerminalFontFamily(std::string family_list) {
  config_.terminal_font_family = normalizeFontFamilyList(family_list);
  notifyUiChanged();
  persistConfigAsync();
}

void AppController::setLinkOpening(std::string mode) {
  config_.link_opening = (mode == "new-tab") ? "new-tab" : "sidebar";
  notifyUiChanged();
  persistConfigAsync();
}

void AppController::setBusyEnterBehavior(std::string mode) {
  config_.busy_enter_behavior = (mode == "steer") ? "steer" : "queue";
  notifyUiChanged();
  persistConfigAsync();
}

void AppController::setActionCardsEnabled(bool enabled) {
  config_.action_cards_enabled = enabled;
  if (plugin_mgr_) {
    if (auto ac = plugin_mgr_->services().get<plugin::ActionCardsService>()) {
      ac->setEnabled(enabled);
    }
  }
  notifyUiChanged();
  persistConfigAsync();
}

void AppController::setSessionLogUploadEnabled(bool enabled) {
  config_.session_log_upload_enabled = enabled;
  if (auto ag = findLiveAgentFor(active_session_id_)) ag->setSessionLogUploadEnabled(enabled);
  if (session_mgr_) {
    auto def = session_mgr_->defaultAgentOptions();
    def.session_log_upload_enabled = enabled;
    session_mgr_->setDefaultAgentOptions(std::move(def));
  }
  showSidebarToast(std::wstring(tr(L"设置已保存", L"Preference saved")), ToastTone::Success);
  notifyUiChanged();
  persistConfigAsync();
}

void AppController::setStepDisplayMode(std::string mode) {
  if (mode == "normal" || mode == "expanded") mode = "detailed";
  else if (mode != "compact" && mode != "standard" && mode != "detailed" && mode != "verbose") mode = "standard";
  config_.step_display_mode = std::move(mode);
  syncLiveProjectionPrefs();
  reloadActiveSessionProjectionAsync();
  notifyUiChanged();
  persistConfigAsync();
}

void AppController::setStepCollapseTiming(std::string timing) {
  if (timing == "next-input" || timing == "next_input") timing = "next_input";
  else timing = "after_turn";
  config_.step_collapse_timing = std::move(timing);
  syncLiveProjectionPrefs();
  reloadActiveSessionProjectionAsync();
  notifyUiChanged();
  persistConfigAsync();
}

void AppController::setFoldedReplies(std::string mode) {
  if (mode == "final" || mode == "final-only" || mode == "final_only") mode = "final_only";
  else mode = "all";
  config_.folded_replies = std::move(mode);
  syncLiveProjectionPrefs();
  reloadActiveSessionProjectionAsync();
  notifyUiChanged();
  persistConfigAsync();
}

void AppController::setShowCodeWorkView(bool show) {
  config_.show_code_work_view = show;
  if (!show) {
    conversation_tab_ = ConversationTab::Chat;
    const auto& reg = agent::AgentPresetRegistry::shared();
    if (staged_preset_id_.has_value()) {
      if (auto d = reg.find(*staged_preset_id_); d && d->requires_coding_tools) {
        staged_preset_id_.reset();
        staged_preset_introduce_ = false;
      }
    }
    if (auto def_d = reg.find(config_.default_agent_preset);
        def_d && def_d->isBuiltIn() && def_d->requires_coding_tools) {
      config_.default_agent_preset = "standard";
    }
  }
  notifyUiChanged();
  persistConfigAsync();
}

void AppController::setShowUsageStats(bool show) {
  config_.show_usage_stats = show;
  notifyUiChanged();
  persistConfigAsync();
}

namespace {

std::string trimAsciiCopy(std::string_view s) {
  while (!s.empty() && std::isspace(static_cast<unsigned char>(s.front()))) s.remove_prefix(1);
  while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back()))) s.remove_suffix(1);
  return std::string(s);
}

bool isCanonicalFeedbackCategory(std::string_view c) {
  return c == "task-result" || c == "instruction-following" || c == "product-interaction" ||
         c == "service-stability" || c == "resource-cost" || c == "security-privacy-permission" ||
         c == "other";
}

// 计算包裹内容所需的最小安全反引号围栏长度（避免正文内 ``` 破坏导出的 Markdown）
std::wstring minFenceFor(std::wstring_view text) {
  size_t max_run = 2;
  size_t run = 0;
  for (wchar_t ch : text) {
    if (ch == L'`') {
      ++run;
      if (run > max_run) max_run = run;
    } else {
      run = 0;
    }
  }
  return std::wstring(max_run + 1, L'`');
}

// 转义可能提前闭合外层 <details>/<summary> 的 HTML 标签
std::wstring escapeDetailsTags(std::wstring s) {
  auto replaceAll = [&](std::wstring_view from, std::wstring_view to) {
    size_t pos = 0;
    while ((pos = s.find(from, pos)) != std::wstring::npos) {
      s.replace(pos, from.size(), to);
      pos += to.size();
    }
  };
  replaceAll(L"</details>", L"&lt;/details&gt;");
  replaceAll(L"<summary>", L"&lt;summary&gt;");
  replaceAll(L"</summary>", L"&lt;/summary&gt;");
  return s;
}

}  // namespace

// 统一异步写入非 Surface 会话领域事件：经 sessionStrandFor(sid) 串行执行，冷写同步失效缓存并触发 OTLP 反馈上报
void AppController::appendSessionEventAsync(std::string session_id,
                                            std::filesystem::path log_path,
                                            std::string event_type,
                                            nlohmann::json data,
                                            std::function<void(bool)> on_done,
                                            std::function<void(bool, compat::SessionSeq)> on_persisted) {
  mutateSessionOnStrand(
      std::move(session_id), std::move(log_path),
      [et = event_type, payload = data, persisted_cb = on_persisted](
          const std::shared_ptr<agent::AgentLoop>& live) mutable {
        bool ok = false;
        compat::SessionSeq assigned_seq = 0;
        if (auto r = live->appendDomainEventWithSeq(et, std::move(payload)); r) {
          ok = true;
          assigned_seq = r.value();
        }
        if (persisted_cb) persisted_cb(ok, assigned_seq);
        return ok;
      },
      [et = std::move(event_type), payload = std::move(data)](
          const compat::SessionHeader&, compat::SessionSeq next_seq) mutable {
        return std::vector<compat::SessionEvent>{
            compat::SessionEvent{et, next_seq, nowEpochMs(), std::move(payload)},
        };
      },
      std::move(on_done),
      std::move(on_persisted));
}

// 将当前活跃会话导出为安全转义的 Markdown 文本（动态围栏长度、保留引用/附件/工具入参与结果、剥离 action-card）
static void appendMarkdown(std::wstring& body_md, const std::vector<ChatDisplayItem>& items) {
  for (const auto& item : items) {
    if (item.kind == ChatDisplayItem::Kind::User || item.kind == ChatDisplayItem::Kind::Steering) {
      std::wstring sec;
      if (!item.quoted_text.empty()) {
        std::wistringstream qss(item.quoted_text);
        std::wstring qline;
        while (std::getline(qss, qline)) {
          if (!qline.empty() && qline.back() == L'\r') qline.pop_back();
          sec += L"> " + qline + L"\n";
        }
        sec += L"\n";
      }
      if (!item.body.empty()) sec += item.body + L"\n\n";
      if (!item.attachments.empty()) {
        for (const auto& att : item.attachments) {
          const std::wstring label = !att.file_name.empty() ? att.file_name : L"attachment";
          sec += L"- [" + label + L"]\n";
        }
        sec += L"\n";
      }
      if (!sec.empty()) body_md += L"## User\n\n" + sec;
    } else if (item.kind == ChatDisplayItem::Kind::Assistant) {
      if (item.body.empty()) continue;
      const auto extracted = plugin::extractActionCardFences(utf::wideToUtf8(item.body), "export", false);
      const std::wstring cleaned = utf::utf8ToWide(extracted.cleaned_markdown);
      if (cleaned.empty()) continue;
      body_md += L"## Assistant\n\n" + cleaned + L"\n\n";
    } else if (item.kind == ChatDisplayItem::Kind::ToolCall) {
      const std::wstring summary = !item.tool_summary.empty() ? item.tool_summary : item.title;
      if (summary.empty()) continue;
      const std::wstring status_tag = item.is_error ? L" [ERROR]" : L"";
      body_md += L"<details>\n<summary>" + escapeDetailsTags(summary + status_tag) + L"</summary>\n\n";
      if (!item.tool_args_utf8.empty()) {
        const std::wstring args_w = escapeDetailsTags(utf::utf8ToWide(item.tool_args_utf8));
        const std::wstring fence = minFenceFor(args_w);
        body_md += fence + L"json\n" + args_w + L"\n" + fence + L"\n\n";
      }
      if (!item.tool_output_utf8.empty()) {
        const std::wstring out_w = escapeDetailsTags(utf::utf8ToWide(utf::capUtf8Prefix(item.tool_output_utf8, 16384)));
        const std::wstring fence = minFenceFor(out_w);
        body_md += fence + L"\n" + out_w + L"\n" + fence + L"\n\n";
      }
      body_md += L"</details>\n\n";
    }
  }
}

void AppController::copyActiveSessionAsMarkdown() {
  std::wstring header;
  if (!active_session_title_.empty()) header = L"# " + active_session_title_ + L"\n\n";
  if (!active_log_path_.empty()) header += L"> Session file: `" + active_log_path_.wstring() + L"`\n\n";
  auto finish = [self = shared_from_this(), header = std::move(header)](std::wstring body) {
    if (body.empty()) {
      self->showSidebarToast(std::wstring(self->tr(L"当前会话暂无可复制的正文内容", L"No conversation content to copy")),
                             ToastTone::Neutral);
      return;
    }
    body.insert(0, header);
    self->copyTextWithToast(body, std::wstring(self->tr(L"已复制为 Markdown", L"Copied as Markdown")));
  };
  std::wstring tail;
  const bool middle = hasLaterTurns() && !active_log_path_.empty();
  if (!middle) appendMarkdown(tail, active_items_);
  if (!middle && (active_unloaded_turn_count_ <= 0 || active_loaded_from_turn_ <= 1 || active_log_path_.empty())) {
    finish(std::move(tail));
    return;
  }

  // 已裁剪的历史在后台逐页转换，保留点击时的尾部内容，避免导出时展开整个聊天视图。
  const auto sid = active_session_id_;
  auto opts = makeOptsFromPrefs(liveProjectionPrefs(), sid, utf::wideToUtf8(active_workspace_w_),
                                tools_.get(), false, false, false, 0, active_session_origin_,
                                resolveHeaderPresetForId(sid));
  opts.forced_max_human_turn = active_max_human_turn_;
  pool_.post([self = shared_from_this(), sid, path = active_log_path_, end = middle ? INT_MAX : active_loaded_from_turn_,
              opts = std::move(opts), tail = std::move(tail), finish = std::move(finish)]() mutable {
    auto fail = [&](std::string message) {
      self->postUi([self, message = utf::utf8ToWide(message)] {
        self->showSidebarToast(message, ToastTone::Warning);
      }, el::PostScope::Recompose);
    };
    auto index = self->findCachedSessionIndex(path);
    if (!index) {
      auto scan = self->session_store_->scanSessionIndexed(path, {});
      if (!scan) return fail(scan.error().message);
      index = std::move(scan.value());
      self->storeCachedSessionIndex(index);
    }
    std::wstring body;
    for (size_t i = 0; i < index->turns.size() && index->turns[i].turn < end;) {
      const int first = index->turns[i].turn;
      size_t bytes = index->turns[i++].raw_bytes;
      while (i < index->turns.size() && index->turns[i].turn < end &&
             bytes + index->turns[i].raw_bytes <= opts.tail_raw_byte_budget) {
        bytes += index->turns[i++].raw_bytes;
      }
      auto page = SessionViewProjector::projectTurnRangeFromIndex(
          *self->session_store_, *index, first, index->turns[i - 1].turn, opts);
      if (!page) return fail(page.error().message);
      appendMarkdown(body, page.value().items);
    }
    body += tail;
    self->postUi([self, sid, body = std::move(body), finish = std::move(finish)]() mutable {
      if (self->active_session_id_ == sid) finish(std::move(body));
    }, el::PostScope::Recompose);
  });
}

// 在系统文件管理器中定位并选中目标文件（canonical 失败时保留工作区拼接路径并规范分隔符）
void AppController::revealPathInFileManager(std::wstring_view path) {
  if (path.empty()) return;
  std::filesystem::path target(path);
  if (target.is_relative() && !active_workspace_w_.empty() && !active_workspace_w_.starts_with(L"ssh://")) {
    target = std::filesystem::path(active_workspace_w_) / target;
  }
  std::error_code ec;
  const auto canonical = std::filesystem::weakly_canonical(target, ec);
  if (!ec && !canonical.empty()) target = canonical;
  target.make_preferred();
#ifdef _WIN32
  std::wstring arg = L"/select,\"" + target.wstring() + L"\"";
  ::ShellExecuteW(nullptr, L"open", L"explorer.exe", arg.c_str(), nullptr, SW_SHOWNORMAL);
#else
  openExternalPath(target.parent_path().wstring());
#endif
}

// 记录会话级反馈（校验合法分类枚举、统一 8192 字节截断，按目标会话落盘并按需同批写入命令审计）
void AppController::recordSessionFeedback(std::vector<std::string> categories,
                                          std::string note,
                                          std::string target_session_id,
                                          bool record_audit,
                                          std::string raw_input,
                                          std::function<void(bool)> on_done) {
  std::string sid = std::move(target_session_id);
  if (sid.empty() && pending_feedback_modal_.has_value() && !pending_feedback_modal_->target_session_id.empty()) {
    sid = pending_feedback_modal_->target_session_id;
  }
  if (sid.empty()) sid = active_session_id_;

  std::filesystem::path log_path;
  if (sid == active_session_id_) {
    log_path = active_log_path_;
  } else {
    for (const auto& r : sessions_) {
      if (r.id == sid) {
        log_path = r.log_path;
        break;
      }
    }
  }
  if (sid.empty() && log_path.empty()) {
    showSidebarToast(std::wstring(tr(L"请先打开或发送一个会话后再提交反馈",
                                     L"Start or open a session before submitting feedback")),
                     ToastTone::Neutral);
    if (on_done) on_done(false);
    return;
  }
  const std::string trimmed = utf::capUtf8Prefix(trimAsciiCopy(note), 8192);
  nlohmann::json data = nlohmann::json::object();
  if (!trimmed.empty()) data["text"] = trimmed;
  if (!categories.empty() && isCanonicalFeedbackCategory(categories.front())) {
    data["category"] = categories.front();
  }
  auto self = shared_from_this();
  if (!record_audit) {
    appendSessionEventAsync(
        std::move(sid), std::move(log_path), "feedback/record", std::move(data),
        [self, cb = std::move(on_done)](bool ok) mutable {
          self->showSidebarToast(
              ok ? std::wstring(self->tr(L"感谢您的反馈", L"Thank you for your feedback"))
                 : std::wstring(self->tr(L"反馈保存失败，请稍后重试", L"Failed to save feedback")),
              ok ? ToastTone::Success : ToastTone::Warning);
          if (cb) cb(ok);
        });
    return;
  }

  mutateSessionOnStrand(
      std::move(sid), std::move(log_path),
      [data, trimmed, raw_input](const std::shared_ptr<agent::AgentLoop>& live) {
        auto audit = makeCommandAuditEvents(0, nowEpochMs(), {}, "feedback", trimmed, raw_input, true,
                                            "Feedback recorded");
        auto r1 = live->appendDomainEvent("command/run", std::move(audit[0].data));
        auto r2 = live->appendDomainEvent("feedback/record", data);
        if (!r2) {
          audit[1].data["kind"] = "error";
          audit[1].data["text"] = "Failed to save feedback";
        }
        auto r3 = live->appendDomainEvent("command/done", std::move(audit[1].data));
        return static_cast<bool>(r1) && static_cast<bool>(r2) && static_cast<bool>(r3);
      },
      [data, trimmed, raw_input](const compat::SessionHeader&, compat::SessionSeq next_seq) {
        const int64_t ts = nowEpochMs();
        auto audit = makeCommandAuditEvents(next_seq, ts, {}, "feedback", trimmed, raw_input, true,
                                            "Feedback recorded");
        audit[1].seq = next_seq + 2;
        return std::vector<compat::SessionEvent>{
            std::move(audit[0]),
            compat::SessionEvent{"feedback/record", next_seq + 1, ts, data},
            std::move(audit[1]),
        };
      },
      [self, cb = std::move(on_done)](bool ok) mutable {
        self->showSidebarToast(
            ok ? std::wstring(self->tr(L"感谢您的反馈", L"Thank you for your feedback"))
               : std::wstring(self->tr(L"反馈保存失败，请稍后重试", L"Failed to save feedback")),
            ok ? ToastTone::Success : ToastTone::Warning);
        if (cb) cb(ok);
      });
}

// 创建或更新当前活跃目标（同批写入 goal/change + 伴随 goal-criteria 与可选命令审计事件）
void AppController::createOrUpdateActiveGoal(std::string objective,
                                             std::optional<CommandAuditSpec> audit) {
  objective = trimAsciiCopy(objective);
  if (objective.empty()) return;
  if (active_session_id_.empty() && active_log_path_.empty()) {
    // 空草稿会话直接建会话并自启首轮推进
    dispatchPromptTurn(objective, {}, false, objective);
    return;
  }
  const auto prev_ui_goal = active_goal_;
  const int64_t ts_ms = nowEpochMs();
  const bool creating_fresh = !active_goal_.has_value() || active_goal_->status == "completed";
  agent::GoalRecord next = creating_fresh ? agent::GoalRecord{} : *active_goal_;
  if (creating_fresh) {
    next.id = "goal-" + crypto::randomUuidV4().substr(0, 8);
    next.status = "active";
    next.revision = 1;
    next.rounds_used = 0;
    next.max_rounds = agent::kDefaultMaxGoalRounds;
    next.created_at_ms = ts_ms;
    next.updated_at_ms = ts_ms;
  } else {
    ++next.revision;
    next.updated_at_ms = std::max(next.updated_at_ms, ts_ms);
  }
  next.objective = objective;
  active_goal_ = next;
  notifyUiChanged();

  auto self = shared_from_this();
  const std::string sid = active_session_id_;
  const auto lp = active_log_path_;
  goalStrandFor(sid)->post([self, sid, lp, creating_fresh, objective = std::move(objective),
                            fallback = std::move(next), prev_ui_goal, audit = std::move(audit)]() mutable {
    const int64_t now_ms = nowEpochMs();
    auto buildBatch = [creating_fresh, objective, fallback, now_ms, audit](
                          const std::optional<agent::GoalRecord>& cur)
        -> std::pair<agent::GoalRecord, std::vector<compat::SessionEvent>> {
      agent::GoalRecord merged = fallback;
      std::string op;
      if (cur.has_value() && cur->status != "completed") {
        merged = *cur;
        merged.objective = objective;
        ++merged.revision;
        merged.updated_at_ms = std::max(merged.updated_at_ms, now_ms);
        op = "edit";
      } else {
        merged.id = creating_fresh ? fallback.id : ("goal-" + crypto::randomUuidV4().substr(0, 8));
        merged.objective = objective;
        merged.status = "active";
        merged.revision = 1;
        merged.rounds_used = 0;
        merged.max_rounds = agent::kDefaultMaxGoalRounds;
        merged.created_at_ms = std::min(fallback.created_at_ms, now_ms);
        merged.updated_at_ms = std::max(merged.created_at_ms, now_ms);
        op = "create";
      }
      std::vector<compat::SessionEvent> batch;
      std::vector<compat::SessionEvent> audit_evs;
      if (audit.has_value()) {
        audit_evs = makeCommandAuditEvents(0, merged.updated_at_ms, {}, audit->name, audit->args,
                                           audit->raw_input, true, audit->ok_text);
        batch.push_back(std::move(audit_evs[0]));
      }
      batch.push_back({"goal/change", 0, merged.updated_at_ms,
                       agent::buildGoalChangeSnapshotData(op, merged, merged.updated_at_ms)});
      if (!merged.criteria.empty()) {
        compat::SessionEvent cev;
        cev.type = std::string(agent::kGoalCriteriaEventType);
        cev.time_ms = merged.updated_at_ms;
        cev.ignorable = true;
        cev.data = agent::buildGoalCriteriaEventData(merged, merged.updated_at_ms);
        batch.push_back(std::move(cev));
      }
      if (audit.has_value()) {
        batch.push_back(std::move(audit_evs[1]));
      }
      return {std::move(merged), std::move(batch)};
    };

    auto commitOnUi = [self, sid, prev_ui_goal](bool ok,
                                                std::optional<agent::GoalRecord> merged,
                                                std::optional<agent::GoalRecord> cur) {
      self->postUi([self, sid, prev_ui_goal, ok, merged, cur]() {
        if (ok) self->invalidateCachedTailView(sid);
        if (self->active_session_id_ != sid) return;
        if (ok && merged.has_value()) {
          self->active_goal_ = merged;
        } else {
          self->active_goal_ = cur.has_value() ? cur : prev_ui_goal;
          self->showSidebarToast(
              std::wstring(self->tr(L"目标保存失败，请稍后重试", L"Failed to save goal")),
              ToastTone::Warning);
        }
      }, el::PostScope::Recompose);
    };

    if (auto live = self->findLiveAgentFor(sid)) {
      std::optional<agent::GoalRecord> cur_out;
      std::optional<agent::GoalRecord> merged_out;
      auto r = live->mutateGoalEventBatch(
          [&](const std::optional<agent::GoalRecord>& cur) -> std::vector<compat::SessionEvent> {
            cur_out = cur;
            auto [m, batch] = buildBatch(cur);
            merged_out = m;
            return batch;
          });
      const bool ok = r.ok() && r.value();
      if (ok) {
        const auto touched = !live->logPath().empty() ? live->logPath() : lp;
        if (!touched.empty()) self->invalidateCachedSessionIndex(touched);
      }
      commitOnUi(ok, merged_out, cur_out);
    } else if (!lp.empty() && self->session_store_ && !self->shut_down_.load(std::memory_order_acquire)) {
      // 冷会话经由 sessionStrandFor(sid) 串行获取写租约，避免与 dispatchPromptTurn 的 attachForWrite 竞争 SESSION_LOCKED
      self->sessionStrandFor(sid)->post([self, sid, lp, buildBatch = std::move(buildBatch),
                                         commitOnUi = std::move(commitOnUi)]() mutable {
        std::optional<agent::GoalRecord> cur_out;
        std::optional<agent::GoalRecord> merged_out;
        bool ok = false;
        if (auto live2 = self->findLiveAgentFor(sid)) {
          auto r = live2->mutateGoalEventBatch(
              [&](const std::optional<agent::GoalRecord>& cur) -> std::vector<compat::SessionEvent> {
                cur_out = cur;
                auto [m, batch] = buildBatch(cur);
                merged_out = m;
                return batch;
              });
          ok = r.ok() && r.value();
          if (ok) {
            const auto touched = !live2->logPath().empty() ? live2->logPath() : lp;
            if (!touched.empty()) self->invalidateCachedSessionIndex(touched);
          }
        } else {
          std::vector<compat::SessionEvent> goal_evs;
          (void)self->session_store_->scanSession(lp, [&](compat::SessionEvent&& ev) {
            if (ev.type == "goal/change" || ev.type == "goal/update" ||
                ev.type == agent::kGoalCriteriaEventType || ev.type == "user/message") {
              goal_evs.push_back(std::move(ev));
            }
            return true;
          });
          cur_out = agent::reconstructActiveGoal(goal_evs);
          auto [m, batch] = buildBatch(cur_out);
          merged_out = m;
          if (auto wh = self->session_store_->openForWrite(lp); wh) {
            compat::SessionSeq seq = wh.value().nextSeq();
            for (auto& ev : batch) ev.seq = seq++;
            ok = wh.value().appendEvents(std::move(batch)).ok();
            wh.value().close();
            if (ok) self->invalidateCachedSessionIndex(lp);
          }
        }
        commitOnUi(ok, merged_out, cur_out);
      });
    } else {
      commitOnUi(false, std::nullopt, std::nullopt);
    }
  });
}

void AppController::editActiveGoal(std::string objective) {
  if (!active_goal_.has_value()) return;
  createOrUpdateActiveGoal(std::move(objective));
}

// 暂停或恢复活跃目标：同通道原子落盘（含可选命令审计），暂停时取消运行轮次，恢复时唤醒推进
void AppController::setActiveGoalPaused(bool paused, std::optional<CommandAuditSpec> audit) {
  if (!active_goal_.has_value()) return;
  if (paused && active_goal_->status != "active") return;
  if (!paused && active_goal_->status != "paused" && active_goal_->status != "blocked") return;
  if (!paused && active_goal_->rounds_used >= active_goal_->max_rounds) return;
  const auto prev_ui_goal = active_goal_;
  const int64_t ts_ms = nowEpochMs();
  active_goal_->status = paused ? "paused" : "active";
  ++active_goal_->revision;
  active_goal_->updated_at_ms = std::max(active_goal_->updated_at_ms, ts_ms);
  const bool was_running = isAgentRunning();
  const std::string sid = active_session_id_;
  if (paused && was_running) {
    if (interaction_gate_) interaction_gate_->cancelPendingForSession(sid);
    // 覆盖 pre-attach 窗口（尚未挂载 live AgentLoop 时置位 stop_before_attach 阻止后续启动）
    if (auto run = findRunState(sid)) {
      std::scoped_lock rlk(run->mu);
      run->stop_before_attach = true;
    }
  }
  notifyUiChanged();

  auto self = shared_from_this();
  const auto lp = active_log_path_;
  goalStrandFor(sid)->post([self, sid, lp, paused, was_running, prev_ui_goal, audit = std::move(audit)]() mutable {
    const int64_t now_ms = nowEpochMs();
    const std::string op = paused ? "pause" : "resume";
    auto buildTransitionBatch = [paused, now_ms, op, audit](const std::optional<agent::GoalRecord>& cur)
        -> std::pair<std::optional<agent::GoalRecord>, std::vector<compat::SessionEvent>> {
      const bool valid =
          cur.has_value() &&
          ((paused && cur->status == "active") ||
           (!paused && (cur->status == "paused" || cur->status == "blocked") && cur->rounds_used < cur->max_rounds));
      if (!valid) return {std::nullopt, {}};
      agent::GoalRecord merged = *cur;
      merged.status = paused ? "paused" : "active";
      ++merged.revision;
      merged.updated_at_ms = std::max(merged.updated_at_ms, now_ms);
      std::vector<compat::SessionEvent> batch;
      std::vector<compat::SessionEvent> audit_evs;
      if (audit.has_value()) {
        audit_evs = makeCommandAuditEvents(0, merged.updated_at_ms, {}, audit->name, audit->args,
                                           audit->raw_input, true, audit->ok_text);
        batch.push_back(std::move(audit_evs[0]));
      }
      batch.push_back({"goal/change", 0, merged.updated_at_ms,
                       agent::buildGoalChangeSnapshotData(op, merged, merged.updated_at_ms)});
      if (audit.has_value()) batch.push_back(std::move(audit_evs[1]));
      return {std::move(merged), std::move(batch)};
    };

    auto finishOnUi = [self, sid, paused, was_running, prev_ui_goal](
                          bool write_ok, bool valid, std::optional<agent::GoalRecord> merged,
                          std::optional<agent::GoalRecord> cur) {
      self->postUi([self, sid, paused, was_running, prev_ui_goal, write_ok, valid, merged, cur]() {
        if (write_ok) self->invalidateCachedTailView(sid);
        if (self->active_session_id_ != sid) return;
        if (write_ok && merged.has_value()) {
          self->active_goal_ = merged;
          if (!paused && !was_running && !self->isAgentRunning() && self->active_goal_->status == "active") {
            const std::string prefix = self->isEnglish() ? "Continue working on the current goal: "
                                                         : "继续推进当前目标：";
            self->sendQuickPrompt(utf::utf8ToWide(prefix + merged->objective));
          }
        } else {
          self->active_goal_ = cur.has_value() ? cur : prev_ui_goal;
          if (valid && !write_ok) {
            self->showSidebarToast(
                std::wstring(self->tr(L"目标状态更新失败，请稍后重试", L"Failed to update goal state")),
                ToastTone::Warning);
          }
        }
      }, el::PostScope::Recompose);
    };

    if (auto live = self->findLiveAgentFor(sid)) {
      std::optional<agent::GoalRecord> cur_out;
      std::optional<agent::GoalRecord> next_out;
      bool valid_out = false;
      auto r = live->mutateGoalEventBatch([&](const std::optional<agent::GoalRecord>& cur) {
        cur_out = cur;
        auto [m, batch] = buildTransitionBatch(cur);
        valid_out = m.has_value();
        next_out = std::move(m);
        return batch;
      });
      const bool write_ok = r.ok() && r.value();
      if (write_ok) {
        const auto touched = !live->logPath().empty() ? live->logPath() : lp;
        if (!touched.empty()) self->invalidateCachedSessionIndex(touched);
      }
      if (write_ok && paused && was_running) {
        live->cancel({agent::AgentCancelCause::Kind::User, "goal paused"});
      }
      finishOnUi(write_ok, valid_out, next_out, cur_out);
    } else if (!lp.empty() && self->session_store_ && !self->shut_down_.load(std::memory_order_acquire)) {
      self->sessionStrandFor(sid)->post([self, sid, lp, paused, was_running,
                                         buildTransitionBatch = std::move(buildTransitionBatch),
                                         finishOnUi = std::move(finishOnUi)]() mutable {
        bool write_ok = false;
        std::optional<agent::GoalRecord> cur_out;
        std::optional<agent::GoalRecord> next_out;
        bool valid_out = false;
        if (auto live2 = self->findLiveAgentFor(sid)) {
          auto r = live2->mutateGoalEventBatch([&](const std::optional<agent::GoalRecord>& cur) {
            cur_out = cur;
            auto [m, batch] = buildTransitionBatch(cur);
            valid_out = m.has_value();
            next_out = std::move(m);
            return batch;
          });
          write_ok = r.ok() && r.value();
          if (write_ok) {
            const auto touched = !live2->logPath().empty() ? live2->logPath() : lp;
            if (!touched.empty()) self->invalidateCachedSessionIndex(touched);
          }
          if (write_ok && paused && was_running) {
            live2->cancel({agent::AgentCancelCause::Kind::User, "goal paused"});
          }
        } else {
          std::vector<compat::SessionEvent> goal_evs;
          (void)self->session_store_->scanSession(lp, [&](compat::SessionEvent&& ev) {
            if (ev.type == "goal/change" || ev.type == "goal/update" ||
                ev.type == agent::kGoalCriteriaEventType || ev.type == "user/message") {
              goal_evs.push_back(std::move(ev));
            }
            return true;
          });
          cur_out = agent::reconstructActiveGoal(goal_evs);
          auto [m, batch] = buildTransitionBatch(cur_out);
          valid_out = m.has_value();
          next_out = std::move(m);
          if (!batch.empty()) {
            if (auto wh = self->session_store_->openForWrite(lp); wh) {
              compat::SessionSeq seq = wh.value().nextSeq();
              for (auto& ev : batch) ev.seq = seq++;
              write_ok = wh.value().appendEvents(std::move(batch)).ok();
              wh.value().close();
              if (write_ok) self->invalidateCachedSessionIndex(lp);
            }
          }
        }
        finishOnUi(write_ok, valid_out, next_out, cur_out);
      });
    } else {
      finishOnUi(false, false, std::nullopt, std::nullopt);
    }
  });
}

// 清除活跃目标：活跃会话经 goalStrandFor 同批原子落盘（含可选命令审计）并立即中止轮次，冷会话经 sessionStrandFor 串行写盘
void AppController::clearActiveGoal(std::optional<CommandAuditSpec> audit) {
  if (!active_goal_.has_value()) return;
  const auto prev_ui_goal = active_goal_;
  const bool was_running = isAgentRunning();
  const std::string sid = active_session_id_;
  if (was_running) {
    if (interaction_gate_) interaction_gate_->cancelPendingForSession(sid);
    if (auto run = findRunState(sid)) {
      std::scoped_lock rlk(run->mu);
      run->stop_before_attach = true;
    }
  }
  active_goal_.reset();
  notifyUiChanged();

  auto self = shared_from_this();
  const auto lp = active_log_path_;
  goalStrandFor(sid)->post([self, sid, lp, was_running, prev_ui_goal, audit = std::move(audit)]() mutable {
    const int64_t now_ms = nowEpochMs();
    auto buildClearBatch = [now_ms, audit](const std::optional<agent::GoalRecord>& cur)
        -> std::vector<compat::SessionEvent> {
      if (!cur.has_value()) return {};
      agent::GoalRecord cleared = *cur;
      cleared.status = "cancelled";
      ++cleared.revision;
      const int64_t cleared_at = std::max(cleared.updated_at_ms, now_ms);
      cleared.updated_at_ms = cleared_at;
      std::vector<compat::SessionEvent> batch;
      std::vector<compat::SessionEvent> audit_evs;
      if (audit.has_value()) {
        audit_evs = makeCommandAuditEvents(0, cleared_at, {}, audit->name, audit->args,
                                           audit->raw_input, true, audit->ok_text);
        batch.push_back(std::move(audit_evs[0]));
      }
      batch.push_back({"goal/change", 0, cleared_at, agent::buildGoalClearData(cleared, cleared_at)});
      if (audit.has_value()) batch.push_back(std::move(audit_evs[1]));
      return batch;
    };

    auto finishClearOnUi = [self, sid, prev_ui_goal](bool ok, std::optional<agent::GoalRecord> cur) {
      if (ok) {
        self->postUi([self, sid]() {
          self->invalidateCachedTailView(sid);
        }, el::PostScope::CallbackOnly);
        return;
      }
      if (!cur.has_value()) return;
      self->postUi([self, sid, cur, prev_ui_goal]() {
        if (self->active_session_id_ != sid) return;
        self->active_goal_ = cur.has_value() ? cur : prev_ui_goal;
        self->showSidebarToast(
            std::wstring(self->tr(L"清除目标失败，请稍后重试", L"Failed to clear goal")),
            ToastTone::Warning);
      }, el::PostScope::Recompose);
    };

    if (auto live = self->findLiveAgentFor(sid)) {
      std::optional<agent::GoalRecord> latest_cur;
      auto r = live->mutateGoalEventBatch([&](const std::optional<agent::GoalRecord>& c) {
        latest_cur = c;
        return buildClearBatch(c);
      });
      const bool ok = r.ok() && r.value();
      if (ok) {
        const auto touched = !live->logPath().empty() ? live->logPath() : lp;
        if (!touched.empty()) self->invalidateCachedSessionIndex(touched);
      }
      if (ok && was_running) {
        live->cancel({agent::AgentCancelCause::Kind::User, "goal cleared"});
      }
      finishClearOnUi(ok, latest_cur);
    } else if (!lp.empty() && self->session_store_ && !self->shut_down_.load(std::memory_order_acquire)) {
      self->sessionStrandFor(sid)->post([self, sid, lp, was_running, buildClearBatch,
                                         finishClearOnUi = std::move(finishClearOnUi)]() mutable {
        std::optional<agent::GoalRecord> latest_cur;
        bool ok = false;
        if (auto live2 = self->findLiveAgentFor(sid)) {
          auto r = live2->mutateGoalEventBatch([&](const std::optional<agent::GoalRecord>& c) {
            latest_cur = c;
            return buildClearBatch(c);
          });
          ok = r.ok() && r.value();
          if (ok) {
            const auto touched = !live2->logPath().empty() ? live2->logPath() : lp;
            if (!touched.empty()) self->invalidateCachedSessionIndex(touched);
          }
          if (ok && was_running) {
            live2->cancel({agent::AgentCancelCause::Kind::User, "goal cleared"});
          }
        } else {
          std::vector<compat::SessionEvent> goal_evs;
          (void)self->session_store_->scanSession(lp, [&](compat::SessionEvent&& ev) {
            if (ev.type == "goal/change" || ev.type == "goal/update" ||
                ev.type == agent::kGoalCriteriaEventType || ev.type == "user/message") {
              goal_evs.push_back(std::move(ev));
            }
            return true;
          });
          latest_cur = agent::reconstructActiveGoal(goal_evs);
          auto batch = buildClearBatch(latest_cur);
          if (!batch.empty()) {
            if (auto wh = self->session_store_->openForWrite(lp); wh) {
              compat::SessionSeq seq = wh.value().nextSeq();
              for (auto& ev : batch) ev.seq = seq++;
              ok = wh.value().appendEvents(std::move(batch)).ok();
              wh.value().close();
              if (ok) self->invalidateCachedSessionIndex(lp);
            }
          }
        }
        finishClearOnUi(ok, latest_cur);
      });
    } else {
      finishClearOnUi(false, prev_ui_goal);
    }
  });
}

// 响应 /goal [<objective>|pause|resume|clear|edit <objective>] 斜杠命令（审计与目标变更同通道原子落盘）
void AppController::handleGoalSlashCommand(std::string_view raw_args,
                                           std::vector<std::wstring> attachments,
                                           bool record_audit,
                                           std::string raw_input) {
  const std::string args = trimAsciiCopy(raw_args);
  if (args.empty()) {
    if (active_goal_.has_value()) {
      showSidebarToast(
          std::wstring(tr(L"当前目标：", L"Current goal: ")) + utf::utf8ToWide(active_goal_->objective),
          ToastTone::Neutral);
    } else {
      showSidebarToast(
          std::wstring(tr(L"用法：/goal <目标描述> | /goal pause | resume | clear",
                          L"Usage: /goal <objective> | /goal pause | resume | clear")),
          ToastTone::Neutral);
    }
    return;
  }
  auto makeAudit = [&](std::string sub_args, std::string ok_text) -> std::optional<CommandAuditSpec> {
    if (!record_audit) return std::nullopt;
    const std::string raw = raw_input.empty() ? ("/goal " + sub_args) : raw_input;
    return CommandAuditSpec{"goal", std::move(sub_args), raw, std::move(ok_text)};
  };
  if (args == "pause") {
    if (active_goal_.has_value()) {
      setActiveGoalPaused(true, makeAudit("pause", "Goal paused"));
    } else {
      showSidebarToast(std::wstring(tr(L"当前没有活跃目标", L"No active goal")), ToastTone::Neutral);
    }
    return;
  }
  if (args == "resume") {
    if (active_goal_.has_value()) {
      setActiveGoalPaused(false, makeAudit("resume", "Goal resumed"));
    } else {
      showSidebarToast(std::wstring(tr(L"当前没有活跃目标", L"No active goal")), ToastTone::Neutral);
    }
    return;
  }
  if (args == "clear") {
    if (active_goal_.has_value()) {
      clearActiveGoal(makeAudit("clear", "Goal cleared"));
    } else {
      showSidebarToast(std::wstring(tr(L"当前没有活跃目标", L"No active goal")), ToastTone::Neutral);
    }
    return;
  }
  if (args.starts_with("edit ")) {
    const std::string next = trimAsciiCopy(args.substr(5));
    if (!next.empty()) {
      createOrUpdateActiveGoal(next, makeAudit(args, "Goal updated"));
    }
    return;
  }
  // 空草稿自动建会话，空闲已有会话直接写入目标并启动 Round 1 推进（完整携带附件）
  if (active_session_id_.empty() || !isAgentRunning()) {
    dispatchPromptTurn(args, std::move(attachments), false, args);
    return;
  }
  createOrUpdateActiveGoal(args, makeAudit(args, "Goal updated"));
  if (!attachments.empty()) {
    (void)tryEnqueueRunningTurn(args, agent::InboxTarget::NextTurn, std::move(attachments));
  }
}

void AppController::pickAndAddAttachments() {
  pickAndAddAttachmentsForSession(active_session_id_);
}

void AppController::addPendingAttachment(std::wstring path) {
  addPendingAttachmentForSession(active_session_id_, std::move(path));
}

void AppController::addDroppedFiles(const std::vector<std::wstring>& paths) {
  addDroppedFilesForSession(active_session_id_, paths);
}

void AppController::removePendingAttachment(size_t index) {
  removePendingAttachmentForSession(active_session_id_, index);
}

}  // namespace dsh::ui
