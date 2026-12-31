#include "ui/state/app_controller.h"

#include "agent/session_manager.h"
#include "compat/paths.h"
#include "compat/session_store.h"

#include <algorithm>
#include <iterator>

namespace dsh::ui {

namespace {

// 按展示项及其主要动态载荷估算，避免在 UI 线程序列化 JSON 或遍历分配器。
constexpr size_t kTailBytes = 2u * 1024u * 1024u;
constexpr size_t kCacheBytes = 8u * 1024u * 1024u;

size_t displayBytes(const ChatDisplayItem& item) {
  size_t bytes = sizeof(item) + item.tool_args_utf8.size() + item.tool_output_utf8.size() +
                 item.tool_meta_json.size() + item.context_source_json.size() +
                 item.diff_before_utf8.size() + item.diff_after_utf8.size() +
                 item.compaction_summary_utf8.size() +
                 sizeof(wchar_t) * (item.body.size() + item.title.size() + item.quoted_text.size() +
                                    item.tool_summary.size() + item.tool_description.size());
  for (const auto& sub : item.sub_calls) {
    bytes += sizeof(sub) + sub.args_utf8.size() + sub.output_utf8.size() + sub.tool_meta_json.size();
  }
  return bytes;
}

struct HistoryTail {
  size_t first = 0;
  size_t bytes = 0;
};

// 只从末尾向前计量，按完整轮次裁剪。最近一轮即使超额也要完整展示。
HistoryTail historyTail(const std::vector<ChatDisplayItem>& items,
                        const std::vector<TurnNavItem>& navs, int max_turns) {
  HistoryTail tail{items.size(), 0};
  int kept = 0;
  for (auto it = navs.rbegin(); it != navs.rend(); ++it) {
    if (!it->loaded) continue;
    if (kept == max_turns) break;
    size_t start = tail.first;
    while (start > 0 && items[start - 1].turn >= it->turn) --start;
    // 轮内可能穿插 turn=0 的提示，导航锚点之前也可能存在系统注入。
    if (it->anchor_item_index >= tail.first) return {0, kCacheBytes + 1};
    start = std::min(start, it->anchor_item_index);
    while (start > 0 && items[start - 1].turn == it->turn) --start;
    while (start > 0 && items[start - 1].turn == 0 &&
           items[start - 1].kind == ChatDisplayItem::Kind::Compaction) --start;
    size_t bytes = 0;
    for (size_t i = start; i < tail.first; ++i) bytes += displayBytes(items[i]);
    if (kept && tail.bytes + bytes > kTailBytes) break;
    tail.bytes += bytes;
    tail.first = start;
    ++kept;
  }
  // 全部轮次仍可见时保留首轮前的分隔线、系统提示和无轮次的独立命令。
  if (kept == 0 || std::none_of(navs.begin(), navs.end(), [&](const auto& nav) {
        return nav.loaded && nav.anchor_item_index < tail.first;
      })) {
    for (size_t i = 0; i < tail.first; ++i) tail.bytes += displayBytes(items[i]);
    tail.first = 0;
  }
  return tail;
}

void shiftHistoryAnchors(std::vector<TurnNavItem>& navs, size_t dropped, int& first, int& unloaded) {
  unloaded = 0;
  first = INT_MAX;
  for (auto& nav : navs) {
    if (nav.loaded && nav.anchor_item_index >= dropped) {
      nav.anchor_item_index -= dropped;
      first = std::min(first, nav.turn);
    } else {
      nav.loaded = false;
      nav.running = false;
      nav.anchor_item_index = 0;
      ++unloaded;
    }
  }
  if (first == INT_MAX) first = 1;
}

}  // namespace

void AppController::loadLaterTurns() {
  if (loading_older_turns_ || !hasLaterTurns() || active_log_path_.empty() ||
      live_turn_prefix_.valid || isSessionActivelyExecuting(active_session_id_)) return;
  for (auto it = active_turn_nav_.rbegin(); it != active_turn_nav_.rend(); ++it) {
    if (it->loaded) {
      loadEarlierTurnRangeAsync(-8, it->turn + 1, 0, 0);
      return;
    }
  }
}

void AppController::trimHistoryPage(bool forward, int keep_from, int keep_to) {
  // 从新页一端向另一端计量，至少保留新页与原来相邻的一轮作为滚动锚点。
  size_t begin = 0, end = active_items_.size();
  if (!keep_from) {
    end = 0;
  } else {
    std::vector<std::pair<int, size_t>> starts;
    for (const auto& nav : active_turn_nav_) {
      if (!nav.loaded || nav.anchor_item_index >= end) continue;
      size_t i = nav.anchor_item_index;
      while (i && active_items_[i - 1].turn == nav.turn) --i;
      while (i && active_items_[i - 1].turn == 0 &&
             active_items_[i - 1].kind == ChatDisplayItem::Kind::Compaction) --i;
      if (!starts.empty() && i <= starts.back().second) return;
      starts.emplace_back(nav.turn, i);
    }
    if (starts.empty()) return;
    starts.front().second = 0;
    size_t bytes = 0;
    // 至少保留 2~3 个相邻轮次作为视口滚动锚点缓冲，避免单个短轮被裁空后锚点丢失导致跳动
    int adjacent_turns = 0;
    size_t adjacent_items = 0;
    for (size_t n = 0; n < starts.size(); ++n) {
      size_t j = forward ? starts.size() - n - 1 : n;
      size_t left = starts[j].second;
      size_t right = j + 1 < starts.size() ? starts[j + 1].second : active_items_.size();
      for (size_t i = left; i < right; ++i) bytes += displayBytes(active_items_[i]);
      const bool has_anchor_buffer =
          adjacent_turns >= 3 || (adjacent_turns >= 2 && adjacent_items >= 10);
      if (has_anchor_buffer && (n >= 16 || bytes > 6u * 1024u * 1024u)) {
        if (forward) begin = right;
        else end = left;
        break;
      }
      if (starts[j].first < keep_from || starts[j].first > keep_to) {
        ++adjacent_turns;
        adjacent_items += (right - left);
      }
    }
  }
  if (begin || end < active_items_.size()) {
    auto old = std::make_shared<std::vector<ChatDisplayItem>>(std::move(active_items_));
    for (size_t i = 0; i < old->size(); ++i) {
      if (i >= begin && i < end) continue;
      auto& item = (*old)[i];
      collapsed_groups_.erase(item.stable_id);
      if ((item.kind == ChatDisplayItem::Kind::User || item.kind == ChatDisplayItem::Kind::Steering) &&
          !item.body.empty()) earlier_prompts_.emplace_back(item.turn, std::move(item.body));
    }
    std::stable_sort(earlier_prompts_.begin(), earlier_prompts_.end(),
                     [](const auto& a, const auto& b) { return a.first < b.first; });
    active_items_.assign(std::make_move_iterator(old->begin() + begin),
                         std::make_move_iterator(old->begin() + end));
    for (auto& nav : active_turn_nav_) {
      if (nav.anchor_item_index >= end) nav.loaded = false;
    }
    shiftHistoryAnchors(active_turn_nav_, begin, active_loaded_from_turn_, active_unloaded_turn_count_);
    pool_.post([old = std::move(old)]() mutable { old.reset(); });
  }
  active_unloaded_turn_count_ = static_cast<int>(std::count_if(
      active_turn_nav_.begin(), active_turn_nav_.end(), [this](const auto& nav) {
        return !nav.loaded && nav.turn < active_loaded_from_turn_;
      }));
}

void AppController::trimCompletedChatHistory() {
  if (hasLaterTurns() || active_log_path_.empty() || loading_older_turns_ || active_turn_nav_.empty() ||
      focusedChatNodeId() != 0) return;
  const auto scroll = savedSessionScrollState(active_session_id_);
  if (scroll && !scroll->sticking) return;

  const auto tail = historyTail(active_items_, active_turn_nav_, kDefaultHistoryWindowTurns);
  if (tail.first == 0) return;

  // 只移动保留的展示项。旧向量连同大块工具输出在后台销毁，避免保留高水位容量。
  auto old = std::make_shared<std::vector<ChatDisplayItem>>(std::move(active_items_));
  for (size_t i = 0; i < tail.first; ++i) {
    auto& item = (*old)[i];
    collapsed_groups_.erase(item.stable_id);
    if ((item.kind == ChatDisplayItem::Kind::User || item.kind == ChatDisplayItem::Kind::Steering) &&
        !item.body.empty()) {
      earlier_prompts_.emplace_back(item.turn, std::move(item.body));
    }
  }
  // 多次前翻再回到末尾后，新增的旧提问可能应插在已保存的提问之前。
  std::stable_sort(earlier_prompts_.begin(), earlier_prompts_.end(),
                   [](const auto& left, const auto& right) { return left.first < right.first; });
  active_items_.assign(std::make_move_iterator(old->begin() + tail.first),
                       std::make_move_iterator(old->end()));
  shiftHistoryAnchors(active_turn_nav_, tail.first, active_loaded_from_turn_, active_unloaded_turn_count_);
  active_history_window_turns_ = kDefaultHistoryWindowTurns;
  pool_.post([old = std::move(old)]() mutable { old.reset(); });
  // 长对话裁出旧轮次后同步回收 UI 渲染缓存与 CRT 堆，防止单会话多轮持续爬升
  el::trimWindowCaches(false);
  scheduleDeferredHeapTrim();
}

void AppController::scheduleIdleSessionRelease(const std::string& session_id) {
  if (session_id.empty() || !session_mgr_ || !session_mgr_->findLiveSession(session_id)) return;
  // 给快速切回留出时间。实际释放前由会话管理器重新检查写入者和后台任务。
  el::postDelayed(2.0, [weak = weak_from_this(), session_id]() {
    auto self = weak.lock();
    if (!self || !self->ui_alive_->load(std::memory_order_acquire) ||
        self->active_session_id_ == session_id || self->isSessionActivelyExecuting(session_id)) return;
    self->pool_.post([manager = self->session_mgr_, session_id]() {
      manager->releaseLargeIdleSession(session_id);
    });
  });
}


void AppController::invalidateCachedTailView(const std::string& session_id) {
  if (session_id.empty()) return;
  for (auto it = cached_tail_views_.begin(); it != cached_tail_views_.end(); ++it) {
    if (it->session_id == session_id) {
      cached_tail_views_.erase(it);
      return;
    }
  }
}

void AppController::cacheCurrentSessionTailSnapshot() {
  if (active_session_id_.empty() || active_log_path_.empty() ||
      loading_active_session_ || !active_session_load_error_.empty() ||
      isSessionActivelyExecuting(active_session_id_) || active_items_.empty()) {
    return;
  }

  std::error_code ec;
  const auto native_path = compat::toNativeLongPath(active_log_path_);
  const auto clean_path = compat::stripNativeLongPathPrefix(active_log_path_);
  const uint64_t fsize = std::filesystem::file_size(native_path, ec);
  if (ec) return;
  const auto mtime = std::filesystem::last_write_time(native_path, ec);
  const int64_t mtime_ns = ec ? 0 : mtime.time_since_epoch().count();

  // 先估算再复制，单个超大会话直接留给磁盘索引按需恢复。
  const auto tail = historyTail(active_items_, active_turn_nav_, kDefaultHistoryWindowTurns);
  size_t bytes = tail.bytes;
  for (const auto& nav : active_turn_nav_) {
    bytes += sizeof(nav) + sizeof(wchar_t) * (nav.prompt.size() + nav.response.size());
  }
  invalidateCachedTailView(active_session_id_);
  if (hasLaterTurns() || bytes > kCacheBytes) {
    // 离开历史中段或超大未缓存会话时清除旧滚动位点，避免回访冷加载最新尾窗时错位跳到顶部
    if (hasLaterTurns() || tail.first > 0) {
      session_scroll_memory_.erase(active_session_id_);
    }
    return;
  }

  ProjectedSessionView snap;
  snap.title = active_session_title_;
  snap.todos = active_todos_;
  snap.spawned_subagents = active_spawned_subagents_;
  snap.agent_team = active_team_projection_;
  snap.active_goal = active_goal_;
  snap.turn_count = active_turn_count_;
  snap.step_count = active_step_count_;
  snap.total_session_tokens = total_session_tokens_;
  snap.cache_hit_percent = cache_hit_percent_;
  snap.session_duration_ms = session_duration_ms_;
  snap.environment_id = active_environment_id_;
  snap.environment_cwd = active_environment_cwd_;
  snap.permission_preset = active_session_permission_mode_;
  const auto cur_sel = activeModelSelection();
  snap.active_provider = cur_sel.provider;
  snap.active_model = cur_sel.model;
  snap.active_reasoning_effort = cur_sel.reasoning_effort;
  snap.plan_mode = plan_mode_;
  snap.recorded_preset = active_session_recorded_preset_.value_or("");
  snap.preset_selectable = active_session_preset_selectable_;
  snap.has_turn_start = active_has_turn_start_;
  snap.has_request_header = active_has_request_header_;
  snap.side_conversation_ids = active_side_conversation_ids_;
  snap.estimated_context_tokens = context_meter_.estimated_tokens;
  snap.reported_context_window = context_meter_.context_window;
  snap.stats = session_stats_;
  snap.context_breakdown = context_meter_.breakdown;
  snap.plugin_records = active_plugin_records_;
  snap.max_human_turn = active_max_human_turn_;
  snap.continuable_error_seq = active_continuable_error_seq_;
  snap.feedback_by_msg_id = active_feedback_by_msg_id_;
  snap.compaction_shadows = active_compaction_shadows_;
  snap.turn_nav_items = active_turn_nav_;

  snap.items.assign(active_items_.begin() + tail.first, active_items_.end());
  shiftHistoryAnchors(snap.turn_nav_items, tail.first, snap.loaded_from_turn, snap.unloaded_turn_count);
  if (tail.first > 0) {
    // 已裁回尾部窗口时清除旧深翻滚动位点，避免回访命中缓存时错位或立即触发自动上翻
    session_scroll_memory_.erase(active_session_id_);
  }

  CachedTailViewEntry entry;
  entry.session_id = active_session_id_;
  entry.log_path = clean_path;
  entry.file_size = fsize;
  entry.mtime_ns = mtime_ns;
  entry.prefs = liveProjectionPrefs();
  entry.view = std::move(snap);
  entry.index = active_session_index_;

  entry.estimated_bytes = bytes;
  cached_tail_views_.push_front(std::move(entry));
  bool evicted = false;
  size_t retained = 0;
  for (const auto& e : cached_tail_views_) retained += e.estimated_bytes;
  while (cached_tail_views_.size() > kCachedTailViewCapacity || retained > kCacheBytes) {
    retained -= cached_tail_views_.back().estimated_bytes;
    cached_tail_views_.pop_back();
    evicted = true;
  }
  if (evicted) {
    scheduleDeferredHeapTrim();
  }
}

std::optional<AppController::CachedTailViewEntry> AppController::lookupCachedTailView(
    const std::string& session_id,
    const std::filesystem::path& log_path) {
  if (session_id.empty() || log_path.empty()) return std::nullopt;
  std::error_code ec;
  const auto native_path = compat::toNativeLongPath(log_path);
  const auto clean_path = compat::stripNativeLongPathPrefix(log_path);
  const uint64_t fsize = std::filesystem::file_size(native_path, ec);
  if (ec) return std::nullopt;
  const auto mtime = std::filesystem::last_write_time(native_path, ec);
  const int64_t mtime_ns = ec ? 0 : mtime.time_since_epoch().count();
  const auto prefs = liveProjectionPrefs();

  for (auto it = cached_tail_views_.begin(); it != cached_tail_views_.end(); ++it) {
    if (it->session_id != session_id) continue;
    if (it->log_path == clean_path && it->file_size == fsize &&
        it->mtime_ns == mtime_ns && it->prefs == prefs) {
      // 命中后直接转移所有权，离开会话时再创建新快照。
      auto hit = std::move(*it);
      cached_tail_views_.erase(it);
      return hit;
    }
    cached_tail_views_.erase(it);
    return std::nullopt;
  }
  return std::nullopt;
}

}  // namespace dsh::ui
