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

#include "ui/state/app_controller_projection_internal.h"

namespace dsh::ui {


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
  bumpAuxiliaryUiVersion();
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
    // 关闭代码工具视图不改变新任务默认；有效默认会按可用性回退到传统模式
    if (auto def_d = reg.find(config_.default_agent_preset);
        def_d && def_d->isBuiltIn() && def_d->requires_coding_tools) {
      config_.default_agent_preset = "ptc";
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

}  // namespace dsh::ui
