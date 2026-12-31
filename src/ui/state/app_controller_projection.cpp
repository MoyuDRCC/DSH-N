#include "ui/state/app_controller.h"
#include "ui/state/app_controller_projection_internal.h"

#include "ui/widgets/markdown_image_cache.h"

#include "agent/agent_loop.h"
#include "agent/goal_state.h"
#include "agent/preset_registry.h"
#include "agent/session_manager.h"
#include "agent/system_prompt.h"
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
  if (prompt_live_settings_) {
    prompt_live_settings_->include_harness_identity.store(config_.include_harness_identity,
                                                          std::memory_order_release);
    prompt_live_settings_->include_runtime_context.store(config_.include_runtime_context,
                                                         std::memory_order_release);
    // 非字符串数组等类型形状错误在解析层已忽略；数组内的重复/缺 rest 由 updateToolOrder 保留上次有效值
    if (!config_.tool_order_shape_invalid) {
      (void)prompt_live_settings_->updateToolOrder(config_.tool_order);
    }
  }
  LiveProjectionPrefs next;
  next.step_display_mode = config_.step_display_mode;
  next.step_collapse_timing = config_.step_collapse_timing;
  next.folded_replies = config_.folded_replies;
  next.english = !config_.language.starts_with("zh");
  next.language = config_.language;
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
                                      std::move(origin), std::move(hdr_preset), projectionTr());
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
                                std::move(origin), std::move(hdr_preset), projectionTr());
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
  // 触发判定需在 view 字段被移动前读取记录的预设
  const bool view_recorded_preset_empty = view.recorded_preset.empty();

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
  // 会话级粘性标志与现有状态 OR 合并，避免尾窗/增量视图把已为真的状态清零
  active_has_turn_start_ = active_has_turn_start_ || view.has_turn_start;
  active_has_request_header_ = active_has_request_header_ || view.has_request_header;
  // 导入/历史未记录预设且已有轮次、无请求头、非隐藏子会话时自动启用 Chat；显式 false 不覆盖
  if (shouldAutoEnableChatOnProjection(config_.chat_enabled.has_value(), view_recorded_preset_empty,
                                       active_has_turn_start_, active_has_request_header_,
                                       active_session_origin_)) {
    config_.chat_enabled = true;
    persistConfigAsync();
  }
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
  if (!active_session_id_.empty()) {
    for (auto& sp : view.spawned_subagents) {
      if (sp.running && !session_live && !isSessionActivelyExecuting(sp.child_session_id)) {
        sp.running = false;
      }
    }
    // 完整投影只替换当前父会话的目录；其它父行与它们的运行计数原样保留。
    subagent_catalog_store_.replaceProjection(active_session_id_, view.spawned_subagents);
  }
  syncSubagentCatalogDerived();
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

  active_has_turn_start_ = active_has_turn_start_ || tail_view.has_turn_start;
  active_has_request_header_ = active_has_request_header_ || tail_view.has_request_header;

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
  if (!active_session_id_.empty() && !tail_view.spawned_subagents.empty()) {
    for (auto& sp : tail_view.spawned_subagents) {
      if (sp.running && !session_live && !isSessionActivelyExecuting(sp.child_session_id)) {
        sp.running = false;
      }
    }
    // tail 是增量目录；只合并本批受影响子项，不把未出现的其他父行/子项清掉。
    subagent_catalog_store_.mergeProjection(active_session_id_, tail_view.spawned_subagents);
    syncSubagentCatalogDerived();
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

}  // namespace dsh::ui
