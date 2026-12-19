#pragma once

#include "plugin/services/ui_contribution_store.h"
#include "ui/plugin_ui/plugin_ui_icons.h"
#include "ui/state/app_controller.h"
#include "ui/theme/dsh_theme.h"
#include "ui/theme/motion_primitives.h"

#include <algorithm>
#include <cmath>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace dsh::ui {

// 侧边栏统一水平布局常量（精确对齐原版 --dsh-sidebar-paint-inset: 3px 与 12px 视觉文字基线）
constexpr float kSidebarRowInsetX = 3.f;      // 行级外留白（悬停底色胶囊左右各缩 3px）
constexpr float kSidebarRowPadL = 9.f;        // 胶囊内左距 = 12px - 3px
constexpr float kSidebarDepthStep = 12.f;     // 工作区树每层缩进增量
constexpr float kSidebarOverflowPadL = 31.f;  // 9(内左距) + 16(前置槽) + 6(间距)，与会话标题首像素精确重合

// 零分配双段 FNV-1a 64 位哈希，用于侧栏行级 Key 隔离
constexpr uint64_t sidebarKeyHash(std::string_view prefix, std::string_view id) noexcept {
  return fnv1a64Str(id, fnv1a64Str(prefix));
}

// 侧边栏 HoverCard 共享分组状态（精确对齐原版 HoverCardGroup：基于指针归属状态机而非时间窗，菜单打开时全局抑制）
struct HoverCardGroupState {
  enum class PointerZone : uint8_t { Outside, List, Card };
  static constexpr el::Color kHoverCardBg = el::Color(0xFF2C2C2Eu);  // 明暗双主题统一 neutral-bluish-850
  static constexpr int kHideGraceMs = 200;

  PointerZone pointer = PointerZone::Outside;
  bool warm = false;
  std::string active_id;
  std::function<void()> close_active;
  std::function<void()> clear_kb_focus;
  std::unordered_set<std::string> open_menu_ids;
  std::unordered_set<std::string> frame_alive_menus;

  void setKeyboardFocus(std::function<void()> closer) {
    if (clear_kb_focus) {
      auto prev = std::move(clear_kb_focus);
      clear_kb_focus = nullptr;
      prev();
    }
    clear_kb_focus = std::move(closer);
  }

  void clearKeyboardFocus() {
    if (clear_kb_focus) {
      auto prev = std::move(clear_kb_focus);
      clear_kb_focus = nullptr;
      prev();
    }
  }

  bool isWarm() const noexcept { return warm; }

  bool hasOpenMenu() const noexcept { return !open_menu_ids.empty(); }

  void enterList() noexcept { pointer = PointerZone::List; }

  void leaveList() noexcept {
    if (pointer == PointerZone::List) {
      pointer = PointerZone::Outside;
      if (active_id.empty()) warm = false;
    }
  }

  void setPanelHovered(const std::string& id, bool hovered) noexcept {
    if (hovered) {
      pointer = PointerZone::Card;
      warm = true;
    } else if (pointer == PointerZone::Card && (active_id.empty() || active_id == id)) {
      pointer = PointerZone::Outside;
      if (active_id.empty()) warm = false;
    }
  }

  void beginFrame() { frame_alive_menus.clear(); }

  void keepMenuAlive(const std::string& menu_id) { frame_alive_menus.insert(menu_id); }

  // 帧末回收已卸载行遗留的菜单状态，避免搜索/折叠/筛选切换后永久锁死 HoverCard
  void endFrame() {
    if (open_menu_ids.empty()) return;
    for (auto it = open_menu_ids.begin(); it != open_menu_ids.end();) {
      if (frame_alive_menus.find(*it) == frame_alive_menus.end()) {
        it = open_menu_ids.erase(it);
      } else {
        ++it;
      }
    }
  }

  void closeActive() {
    if (close_active) {
      auto prev_close = std::move(close_active);
      active_id.clear();
      if (pointer != PointerZone::List) {
        pointer = PointerZone::Outside;
        warm = false;
      }
      prev_close();
    }
  }

  void setMenuOpen(const std::string& menu_id, bool open) {
    if (open) {
      open_menu_ids.insert(menu_id);
      closeActive();
    } else {
      open_menu_ids.erase(menu_id);
    }
  }

  void activate(std::string id, std::function<void()> closer) {
    if (!active_id.empty() && active_id != id && close_active) {
      auto prev_close = std::move(close_active);
      active_id.clear();
      prev_close();
    }
    if (pointer == PointerZone::List || pointer == PointerZone::Card) {
      warm = true;
    }
    active_id = std::move(id);
    close_active = std::move(closer);
  }

  void deactivate(const std::string& id) noexcept {
    if (active_id == id) {
      active_id.clear();
      close_active = nullptr;
      if (pointer != PointerZone::List) {
        pointer = PointerZone::Outside;
        warm = false;
      }
    }
  }
};

// 侧边栏导航区与工作区列表的同步滚动交接（对齐原版 scroll-handoff.ts：向下先滚走顶部导航并无缝续滚列表，向上先回顶再还原导航）
struct SidebarScrollHandoff {
  float nav_height = 0.f;          // 顶部导航区（插件/自动化/更多）自然高度
  float nav_offset = 0.f;          // 当前已滚出的导航像素 [0, max_nav_offset]
  float laid_out_nav_offset = 0.f; // 上一次实际提交给布局引擎的导航收起高度（与 sr.h 同帧对齐）
  float max_nav_offset = 0.f;      // 基于总溢出量推导的导航最大可收起高度，避免收起后视口变大引发回弹抖动
  float combined_overflow = 0.f;   // 导航区 + 列表区的总溢出高度（对 nav_offset 保持不变）
  float list_scroll_y = 0.f;       // 下方列表当前纵向滚动偏移
  float list_max_scroll_y = 0.f;   // 下方列表最大可滚动距离
  bool list_overflow = false;      // 导航 + 列表总内容是否溢出需要滚动
  bool list_measured = false;      // 是否已完成至少一次列表视口与内容高度采样
  el::NodeRef list_scroll_ref{};   // 下方列表 Scroll 节点引用，用于跨边界无缝续滚
  std::function<void()> on_change; // 仅刷新侧栏局部 Scope，不触发全局 requestCompose

  void notifyChanged() const {
    if (on_change) on_change();
    else el::requestCompose();
  }

  // 按单次滚轮增量同步切分到导航区与下方列表，返回是否已接管消费
  bool scrollSplit(float delta_px) {
    if (std::fabs(delta_px) < 0.01f) return false;
    const float cur_list = list_scroll_ref.valid() ? el::nodeScrollOffset(list_scroll_ref) : list_scroll_y;
    const float nav_limit = list_measured ? std::clamp(max_nav_offset, 0.f, nav_height) : nav_height;
    if (delta_px > 0.f) {
      if (nav_limit <= 1.f) return false;
      if (nav_offset >= nav_limit - 0.5f) return false;  // 导航已收起到上限，交由下方列表原生滚动
      if (!list_overflow && nav_offset <= 0.5f) return false;
      const float nav_take = std::min(delta_px, nav_limit - nav_offset);
      nav_offset = std::clamp(nav_offset + nav_take, 0.f, nav_limit);
      const float rest = delta_px - nav_take;
      const float post_list_max = std::max(0.f, combined_overflow - nav_offset);
      if (rest > 0.5f && list_scroll_ref.valid() && post_list_max > 0.5f) {
        const float next_list = std::clamp(cur_list + rest, 0.f, post_list_max);
        el::setScrollOffset(list_scroll_ref, next_list);
        list_scroll_y = next_list;
      }
      notifyChanged();
      return true;
    }
    // 向上滚动：下方列表若能全部吸收则走原生；跨过列表顶部边界时将剩余距离同步还原顶部导航
    if (nav_offset <= 0.5f) return false;
    const float up_need = -delta_px;
    if (cur_list >= up_need + 0.5f) return false;
    if (cur_list > 0.5f && list_scroll_ref.valid()) {
      el::setScrollOffset(list_scroll_ref, 0.f);
      list_scroll_y = 0.f;
    }
    const float rest_up = up_need - cur_list;
    nav_offset = std::max(0.f, nav_offset - rest_up);
    notifyChanged();
    return true;
  }
};

// 列表行动画追踪器（对齐原版 AnimatedRows：首次交互后激活，保留行 200ms ease-out 滑移、新增行 100ms 淡入、移除行 100ms 淡出）
struct SidebarFlipTracker {
  struct RowMotion {
    float dy = 0.f;
    float opacity = 1.f;
  };
  struct ActiveMove {
    float from_dy = 0.f;
    double start_ms = 0.0;
  };
  struct RowGhost {
    float slot_y = 0.f;
    float pad_left = kSidebarRowPadL;
    std::wstring title;
    bool is_workspace = false;
    bool is_ssh = false;
    bool expanded = false;
  };
  struct ExitingRow {
    std::string key;
    RowGhost ghost;
    double start_ms = 0.0;
  };
  static constexpr double kGlideDurationMs = 200.0;
  static constexpr double kFadeDurationMs = 100.0;
  static constexpr size_t kMaxExitingRows = 16;

  struct ResetKey {
    int group_mode = 0;
    int sort_mode = 0;
    int filter_mode = 0;
    uint64_t wm_motion_key = 0;
    bool nested = false;
    std::string plugin_mode_id;
    int plugin_view = 0;
    std::string plugin_drill_id;
    bool search_open = false;
    bool operator==(const ResetKey&) const = default;
  };

  ResetKey last_reset_key{};
  bool has_reset_key = false;
  bool suppress = false;
  bool initialized = false;
  bool armed = false;  // 对齐原版 AnimatedRows.armed：首次用户交互后再启用行动画，避免冷启动跳动
  bool frame_needs_tick = false;
  std::function<void()> on_tick;  // 仅驱动工作区树局部 Scope 步进，避免全局 requestCompose
  std::unordered_map<std::string, RowGhost> prev_rows;
  std::unordered_map<std::string, RowGhost> curr_rows;
  std::unordered_map<std::string, ActiveMove> moves;
  std::unordered_map<std::string, double> fade_in_start;
  std::vector<ExitingRow> exiting_rows;

  void arm() noexcept { armed = true; }

  void resetMotion() {
    prev_rows.clear();
    curr_rows.clear();
    moves.clear();
    fade_in_start.clear();
    exiting_rows.clear();
    initialized = false;
    frame_needs_tick = false;
  }

  void beginFrame(const ResetKey& reset_key, bool suppress_motion) {
    suppress = suppress_motion;
    frame_needs_tick = false;
    curr_rows.clear();
    if (!has_reset_key || !(last_reset_key == reset_key)) {
      last_reset_key = reset_key;
      has_reset_key = true;
      resetMotion();
    } else if (suppress || el::isReducedMotion()) {
      moves.clear();
      fade_in_start.clear();
      exiting_rows.clear();
    }
  }

  RowMotion stepRow(const std::string& key,
                    float slot_y,
                    double now_ms,
                    float pad_left = kSidebarRowPadL,
                    std::wstring_view title = {},
                    bool is_workspace = false,
                    bool is_ssh = false,
                    bool expanded = false) {
    // 减弱动效时零开销早退，免去每帧 200+ 行字符串与映射拷贝
    if (el::isReducedMotion()) return {0.f, 1.f};
    if (curr_rows.contains(key)) return {0.f, 1.f};
    curr_rows.emplace(key, RowGhost{slot_y, pad_left, std::wstring(title), is_workspace, is_ssh, expanded});
    if (suppress || !armed) return {0.f, 1.f};

    float cur_dy = 0.f;
    if (auto mit = moves.find(key); mit != moves.end()) {
      const double t = std::clamp((now_ms - mit->second.start_ms) / kGlideDurationMs, 0.0, 1.0);
      if (t >= 1.0) {
        moves.erase(mit);
      } else {
        const float inv = static_cast<float>(1.0 - t);
        cur_dy = mit->second.from_dy * inv * inv * inv;
      }
    }

    float cur_op = 1.f;
    if (auto fit = fade_in_start.find(key); fit != fade_in_start.end()) {
      const double t = std::clamp((now_ms - fit->second) / kFadeDurationMs, 0.0, 1.0);
      if (t >= 1.0) {
        fade_in_start.erase(fit);
      } else {
        const float inv = static_cast<float>(1.0 - t);
        cur_op = 1.f - inv * inv;
      }
    }

    if (initialized) {
      if (auto pit = prev_rows.find(key); pit != prev_rows.end()) {
        const float diff = pit->second.slot_y - slot_y;
        if (std::fabs(diff) > 1.f && std::fabs(diff) < 800.f) {
          const float next_from = std::clamp(cur_dy + diff, -800.f, 800.f);
          moves[key] = {next_from, now_ms};
          cur_dy = next_from;
        }
      } else if (!fade_in_start.contains(key)) {
        // 新出现行（展开工作区/新建会话等）执行 100ms ease-out 淡入
        fade_in_start[key] = now_ms;
        cur_op = 0.f;
      }
    }

    if (moves.contains(key) || fade_in_start.contains(key)) frame_needs_tick = true;
    return {cur_dy, cur_op};
  }

  void endFrame(double now_ms = 0.0, float view_top = -1.f, float view_bottom = -1.f) {
    const bool reduced = el::isReducedMotion();
    if (initialized && armed && !suppress && !reduced && now_ms > 0.0) {
      // 清理已到期或重新出现的退场行
      exiting_rows.erase(
          std::remove_if(exiting_rows.begin(), exiting_rows.end(),
                         [&](const ExitingRow& ex) {
                           return curr_rows.contains(ex.key) || (now_ms - ex.start_ms) >= kFadeDurationMs;
                         }),
          exiting_rows.end());
      // 对比 prev - curr 捕获本帧移除且处于当前滚动视口内的行（上限 16 条）
      for (const auto& [k, ghost] : prev_rows) {
        if (exiting_rows.size() >= kMaxExitingRows) break;
        if (curr_rows.contains(k) || ghost.title.empty()) continue;
        if (view_bottom > view_top) {
          if (ghost.slot_y + 32.f < view_top - 32.f || ghost.slot_y > view_bottom + 32.f) continue;
        }
        const bool already = std::any_of(exiting_rows.begin(), exiting_rows.end(),
                                         [&](const ExitingRow& ex) { return ex.key == k; });
        if (!already) {
          exiting_rows.push_back({k, ghost, now_ms});
        }
      }
      if (!exiting_rows.empty()) frame_needs_tick = true;
    } else {
      exiting_rows.clear();
    }

    prev_rows.swap(curr_rows);
    curr_rows.clear();
    initialized = true;
    for (auto it = moves.begin(); it != moves.end();) {
      if (!prev_rows.contains(it->first)) it = moves.erase(it);
      else ++it;
    }
    for (auto it = fade_in_start.begin(); it != fade_in_start.end();) {
      if (!prev_rows.contains(it->first)) it = fade_in_start.erase(it);
      else ++it;
    }
    if (frame_needs_tick && on_tick) on_tick();
  }
};

// 侧边栏工作区/会话/分类拖拽排序共享状态（基于已渲染节点实时坐标解算目标行、上下插入线、跨组高亮与跟手幽灵预览）
struct SidebarDragState {
  enum class Kind : uint8_t { None, Workspace, Session, Category };
  struct RowEntry {
    Kind kind = Kind::None;
    std::string id;
    std::string scope_key;
    std::string parent_key;
    std::string group_id;  // 外部插件分组模式下，Workspace 所属分类 ID 或 Category 自身 ID
    bool pinned = false;
    bool can_manage = true;
    bool is_blank = false;  // 空白占位行：禁止普通会话插入到空白行上方
    el::NodeRef node;       // 行自身节点
    el::NodeRef group_node; // 工作区整组外层 Column 节点（用于整组命中与底部插入线定位）
  };

  Kind kind = Kind::None;
  bool active = false;
  bool cross_group_mode = false;
  std::string active_plugin_mode_id;
  std::string drag_id;
  std::string drag_ws_id;
  std::string scope_key;
  std::string drag_parent_key;
  std::string drag_group_id;
  bool drag_pinned = false;
  float start_y = 0.f;
  float pointer_x = 0.f;
  float pointer_y = 0.f;
  double last_auto_scroll_ms = 0.0;
  std::function<void(float, float)> on_preview_move;  // 仅驱动拖拽幽灵预览层局部 Scope 更新，避免每像素全树重组
  std::function<void()> on_target_change;             // 仅驱动工作区树局部 Scope 刷新落点插入线，避免全局 requestCompose
  std::wstring preview_title;
  DshIcon preview_icon = DshIcon::FolderClosed;
  std::string drop_target_id;
  std::string drop_group_id;  // 拖放工作区命中分类头或跨分类工作区时的目标分类 ID
  bool drop_after = false;
  std::vector<RowEntry> rows;

  void notifyPreviewMove(float x, float y) {
    pointer_x = x;
    pointer_y = y;
    if (on_preview_move) on_preview_move(x, y);
  }

  void notifyTargetChange() const {
    if (on_target_change) on_target_change();
    else el::requestCompose();
  }

  void beginFrame() { rows.clear(); }

  void registerRow(Kind k,
                   std::string id,
                   std::string scope,
                   std::string parent,
                   bool pinned,
                   bool can_manage,
                   el::NodeRef node,
                   std::string group_id = {},
                   bool is_blank = false,
                   el::NodeRef group_node = {}) {
    rows.push_back({k, std::move(id), std::move(scope), std::move(parent), std::move(group_id),
                    pinned, can_manage, is_blank, node, group_node});
  }

  // 为最近登记的工作区行回填整组外层容器节点引用（用于整组命中与底部插入线坐标）
  void attachWorkspaceGroupNode(std::string_view ws_key, el::NodeRef group_node) {
    if (!group_node.valid()) return;
    for (auto it = rows.rbegin(); it != rows.rend(); ++it) {
      if (it->kind == Kind::Workspace && it->id == ws_key) {
        it->group_node = group_node;
        return;
      }
    }
  }

  // 根据当前指针窗口纵坐标实时解算落点目标与上下插入线，返回目标是否发生变化
  bool updateDropTarget(float window_y) {
    if (!active || kind == Kind::None) return false;
    std::string next_target;
    std::string next_group;
    bool next_after = false;

    // 跨分组模式拖放工作区：若指针直接落在任意分类标题行上，优先高亮该分类（支持拖入未分类）
    if (kind == Kind::Workspace && cross_group_mode) {
      for (const auto& entry : rows) {
        if (entry.kind != Kind::Category) continue;
        el::Rect r{};
        if (!entry.node.valid() || !el::nodeRect(entry.node, &r) || r.h <= 0.f) continue;
        if (window_y >= r.y && window_y <= r.bottom()) {
          next_group = entry.id;
          if (drop_target_id == next_target && drop_group_id == next_group && drop_after == next_after) return false;
          drop_target_id = std::move(next_target);
          drop_group_id = std::move(next_group);
          drop_after = next_after;
          return true;
        }
      }
    }

    auto resolveEntryRect = [](const RowEntry& entry, el::Rect& out) -> bool {
      const el::NodeRef ref = (entry.kind == Kind::Workspace && entry.group_node.valid())
                                  ? entry.group_node
                                  : entry.node;
      return ref.valid() && el::nodeRect(ref, &out) && out.h > 0.f;
    };

    auto isDescendantWorkspace = [&](const std::string& candidate_key) -> bool {
      if (kind != Kind::Workspace || drag_id.empty() || candidate_key.size() <= drag_id.size()) return false;
      return candidate_key.starts_with(drag_id) && candidate_key[drag_id.size()] == '/';
    };

    // 收集本次拖拽的合法候选行及其布局矩形（过滤不可管理项、不同作用域与被拖工作区的后代）
    struct EligibleRow {
      const RowEntry* entry = nullptr;
      el::Rect rect{};
    };
    std::vector<EligibleRow> eligible;
    eligible.reserve(rows.size());
    for (const auto& entry : rows) {
      if (entry.kind != kind) continue;
      if (kind == Kind::Workspace) {
        if (!entry.can_manage) continue;
        // 同桶（含非跨组模式）仅允许同父级兄弟重排，杜绝嵌套子工作区拖到父工作区产生无效插入线
        if ((!cross_group_mode || entry.group_id == drag_group_id) && entry.parent_key != drag_parent_key) continue;
        if (isDescendantWorkspace(entry.id)) continue;
      } else if (kind == Kind::Category) {
        if (!entry.can_manage || entry.pinned != drag_pinned) continue;
      } else {
        if (entry.scope_key != scope_key || entry.pinned != drag_pinned) continue;
      }
      el::Rect r{};
      if (!resolveEntryRect(entry, r)) continue;
      eligible.push_back({&entry, r});
    }

    const EligibleRow* first_el = nullptr;
    const EligibleRow* last_el = nullptr;
    const EligibleRow* best_hit = nullptr;
    for (const auto& el_row : eligible) {
      if (!first_el || el_row.rect.y < first_el->rect.y) first_el = &el_row;
      if (!last_el || el_row.rect.bottom() > last_el->rect.bottom()) last_el = &el_row;
      if (window_y >= el_row.rect.y && window_y <= el_row.rect.bottom()) {
        // 跨分组嵌套工作区下优先命中面积最内层（高度最小）的包裹节点，防止父工作区吞噬子工作区
        if (!best_hit || el_row.rect.h < best_hit->rect.h) {
          best_hit = &el_row;
        }
      }
    }

    if (best_hit) {
      if (best_hit->entry->id != drag_id) {
        next_target = best_hit->entry->id;
        next_group = best_hit->entry->group_id;
        // 空白占位行固定保护首行：禁止拖放插入到空白行之前
        next_after = best_hit->entry->is_blank
                         ? true
                         : (window_y >= best_hit->rect.y + best_hit->rect.h * 0.5f);
      }
    } else if (first_el && window_y < first_el->rect.y && first_el->entry->id != drag_id) {
      next_target = first_el->entry->id;
      next_group = first_el->entry->group_id;
      next_after = first_el->entry->is_blank;
    } else if (last_el && window_y > last_el->rect.bottom() && last_el->entry->id != drag_id) {
      next_target = last_el->entry->id;
      next_group = last_el->entry->group_id;
      next_after = true;
    }

    // 在同分组且同父级兄弟序列内抑制紧邻自身上下边界的无操作（no-op）插入线（对齐原版 WorkspaceBrowser.tsx）
    if (!next_target.empty()) {
      const bool same_group = !cross_group_mode || (next_group == drag_group_id);
      if (same_group) {
        size_t drag_pos = std::string::npos;
        size_t target_pos = std::string::npos;
        size_t sib_idx = 0;
        for (const auto& er : eligible) {
          if (kind == Kind::Workspace) {
            if (cross_group_mode && er.entry->group_id != drag_group_id) continue;
            if (er.entry->parent_key != drag_parent_key) continue;
          }
          if (er.entry->id == drag_id) drag_pos = sib_idx;
          if (er.entry->id == next_target) target_pos = sib_idx;
          ++sib_idx;
        }
        if (drag_pos != std::string::npos && target_pos != std::string::npos) {
          if ((target_pos + 1 == drag_pos && next_after) ||
              (drag_pos + 1 == target_pos && !next_after)) {
            next_target.clear();
            next_group.clear();
            next_after = false;
          }
        }
      }
    }

    if (drop_target_id == next_target && drop_group_id == next_group && drop_after == next_after) return false;
    drop_target_id = std::move(next_target);
    drop_group_id = std::move(next_group);
    drop_after = next_after;
    return true;
  }

  void reset() {
    kind = Kind::None;
    active = false;
    drag_id.clear();
    drag_ws_id.clear();
    scope_key.clear();
    drag_parent_key.clear();
    drag_group_id.clear();
    drag_pinned = false;
    preview_title.clear();
    drop_target_id.clear();
    drop_group_id.clear();
    drop_after = false;
    last_auto_scroll_ms = 0.0;
  }
};

// 菜单项共享元数据（供右键 ContextMenu 与 ... Dropdown 统一构造，含图标、插件语义图标、分割线、危险态、快捷键提示与禁用态）
struct SidebarMenuSpec {
  std::wstring key;
  std::wstring label;
  DshIcon icon = DshIcon::EditPen;
  bool divided = false;
  bool danger = false;
  std::wstring shortcut;
  bool disabled = false;
  std::string plugin_icon;
};

// 插件菜单 0ms 本地 when 条件求值上下文
struct PluginMenuEvalCtx {
  bool has_groups = false;
  bool in_group_mode = false;
  bool in_drill_mode = false;
  bool is_assigned = false;
  bool is_remote = false;
  bool is_archived = false;
  bool is_pinned = false;
  bool is_running = false;
};

bool evalPluginMenuWhen(std::string_view expr, const PluginMenuEvalCtx& ctx);

inline void fillDropdownAndContextItems(const std::vector<SidebarMenuSpec>& specs,
                                        std::vector<el::ui::DropdownItem>* dd,
                                        std::vector<el::ui::ContextMenuItem>* ctx) {
  if (dd) {
    dd->clear();
    dd->reserve(specs.size());
    for (const auto& s : specs) {
      dd->push_back({s.key, s.label, {}, s.disabled, s.divided, s.danger});
    }
  }
  if (ctx) {
    ctx->clear();
    ctx->reserve(specs.size());
    for (const auto& s : specs) {
      ctx->push_back({s.key, s.label, {}, s.shortcut, s.disabled, s.divided, s.danger});
    }
  }
}

// 统一渲染侧边栏工作区/会话菜单项（供右键 ContextMenu 与 ... Dropdown 共享图标、快捷键、间距、禁用与危险态字色）
inline void renderSidebarMenuItemRow(const DshPalette& pal,
                                     const std::vector<SidebarMenuSpec>& specs,
                                     std::wstring_view key,
                                     std::wstring_view label,
                                     bool danger,
                                     bool disabled = false) {
  DshIcon ic = DshIcon::EditPen;
  std::wstring_view shortcut;
  std::string_view plugin_icon;
  for (const auto& s : specs) {
    if (s.key == key) {
      ic = s.icon;
      shortcut = s.shortcut;
      plugin_icon = s.plugin_icon;
      break;
    }
  }
  el::ui::Row(
      el::Mod()
          .fillMaxWidth()
          .fillMaxHeight()
          .padding(8.f, 0.f)
          .gapSize(6.f)
          .alignItems(el::Align::Center),
      [&]() {
        const el::Color icon_col = disabled ? pal.text_muted : (danger ? pal.danger : pal.text_secondary);
        const auto text_tok = disabled ? el::Tk::kColorTextDisabled
                                       : (danger ? el::Tk::kColorDanger : el::Tk::kColorTextPrimary);
        if (!plugin_icon.empty()) renderPluginSemanticIcon(plugin_icon, 14.f, icon_col);
        else renderDshIcon(ic, 14.f, icon_col);
        el::FontSpec mf = el::Tok::font(el::Tk::kFontBase);
        mf.size = 13.f;
        el::ui::TextProps tp{label, el::Tk::kFontBase, text_tok};
        tp.fontSpec = &mf;
        tp.wrap = false;
        tp.maxLines = 1;
        el::ui::Text(tp, el::Mod().growWeight(1.f));
        if (!shortcut.empty()) {
          el::FontSpec sf = el::Tok::font(el::Tk::kFontBase);
          sf.size = 11.5f;
          el::ui::TextProps sp{shortcut, el::Tk::kFontBase, el::Tk::kColorTextPlaceholder};
          sp.fontSpec = &sf;
          sp.wrap = false;
          sp.maxLines = 1;
          el::ui::Text(sp);
        }
      });
}

// 跨帧插件代次缓存（插件代次未变时零锁表、零拷贝，覆盖全部侧栏分组与菜单槽位）
struct SidebarPluginCache {
  uint64_t gen = UINT64_MAX;
  std::vector<plugin::SidebarGroupModeSnapshot> group_modes;
  std::vector<plugin::ContributedMenuItem> session_plugin_menus;
  std::vector<plugin::ContributedMenuItem> workspace_plugin_menus;
  std::vector<plugin::ContributedMenuItem> view_option_plugin_menus;
  std::vector<plugin::ContributedMenuItem> header_add_plugin_menus;
  std::vector<plugin::WorkspaceHeaderActionItem> workspace_header_actions;
  bool has_any_groups = false;
  bool has_session_badges = false;
  bool has_workspace_marks = false;
};

// 侧栏单帧共享只读快照（插件列表直接引用 SidebarPluginCache，全程零深拷贝）
struct SidebarFrameCtx {
  int64_t now_epoch_ms = 0;
  std::unordered_set<std::string> live_running_ids;
  const SubagentCatalogStore* subagent_catalog = nullptr;
  std::string active_plugin_mode_id;
  const SidebarPluginCache* plugins = nullptr;
  std::wstring sc_rename;
  std::wstring sc_toggle_read;
  std::wstring sc_fork;
  std::wstring sc_archive;
  std::wstring sc_new_session;

  const std::vector<plugin::SidebarGroupModeSnapshot>& groupModes() const noexcept {
    static const std::vector<plugin::SidebarGroupModeSnapshot> kEmpty;
    return plugins ? plugins->group_modes : kEmpty;
  }
  const std::vector<plugin::ContributedMenuItem>& sessionPluginMenus() const noexcept {
    static const std::vector<plugin::ContributedMenuItem> kEmpty;
    return plugins ? plugins->session_plugin_menus : kEmpty;
  }
  const std::vector<plugin::ContributedMenuItem>& workspacePluginMenus() const noexcept {
    static const std::vector<plugin::ContributedMenuItem> kEmpty;
    return plugins ? plugins->workspace_plugin_menus : kEmpty;
  }
  const std::vector<plugin::ContributedMenuItem>& viewOptionPluginMenus() const noexcept {
    static const std::vector<plugin::ContributedMenuItem> kEmpty;
    return plugins ? plugins->view_option_plugin_menus : kEmpty;
  }
  const std::vector<plugin::ContributedMenuItem>& headerAddPluginMenus() const noexcept {
    static const std::vector<plugin::ContributedMenuItem> kEmpty;
    return plugins ? plugins->header_add_plugin_menus : kEmpty;
  }
  const std::vector<plugin::WorkspaceHeaderActionItem>& workspaceHeaderActions() const noexcept {
    static const std::vector<plugin::WorkspaceHeaderActionItem> kEmpty;
    return plugins ? plugins->workspace_header_actions : kEmpty;
  }
  bool hasAnyGroups() const noexcept { return plugins && plugins->has_any_groups; }
  bool hasSessionBadges() const noexcept { return plugins && plugins->has_session_badges; }
  bool hasWorkspaceMarks() const noexcept { return plugins && plugins->has_workspace_marks; }

  bool isSessionExecuting(const SessionListRow& row) const noexcept {
    return row.running_bg || live_running_ids.contains(row.id);
  }
  int runningSubagents(const SessionListRow& row) const noexcept {
    return subagent_catalog ? subagent_catalog->runningCount(row.id) : row.running_subagents;
  }
  bool isSessionLive(const SessionListRow& row) const noexcept {
    return isSessionExecuting(row) || runningSubagents(row) > 0;
  }
};

// 会话行零分配前置状态徽标（列表常规渲染仅需此轻量结果；HoverCard 状态明细栈按需延迟生成）
struct SessionRowBadge {
  SessionDotState dot = SessionDotState::Idle;
  std::wstring_view compact_pending_label;
  bool show_schedule_mark = false;
};

// 推导单个会话的 16px 前置状态点与 HoverCard 多行状态栈（精确对齐原版 Rows.tsx sessionStatuses）
struct ResolvedSessionStatus {
  struct StatusLine {
    SessionDotState dot = SessionDotState::Idle;
    std::wstring label;
  };
  SessionDotState dot = SessionDotState::Idle;
  std::wstring compact_pending_label;
  std::vector<StatusLine> lines;
  bool show_schedule_mark = false;
};

SessionRowBadge resolveSessionRowBadge(const std::shared_ptr<AppController>& ctrl,
                                       const SessionListRow& row,
                                       const SidebarFrameCtx& frame_ctx) noexcept;

ResolvedSessionStatus resolveSessionStatus(const std::shared_ptr<AppController>& ctrl,
                                           const SessionListRow& row,
                                           const SidebarFrameCtx& frame_ctx);

inline el::ui::PopoverProps makeSidebarHoverCardProps(const std::shared_ptr<HoverCardGroupState>& hc_group,
                                                      std::string hc_id,
                                                      bool disabled) {
  el::ui::PopoverProps pop;
  pop.trigger = el::ui::PopoverTrigger::Hover;
  pop.placement = el::Placement::RightStart;
  pop.width = 244.f;
  pop.paddingX = 16.f;
  pop.paddingY = 12.f;
  pop.anchorMargin = 8.f;
  pop.showBorder = false;
  pop.animate = false;
  pop.customBg = HoverCardGroupState::kHoverCardBg;
  pop.showAfter = hc_group->isWarm() ? 0 : 800;
  pop.hideAfter = HoverCardGroupState::kHideGraceMs;
  pop.showArrow = false;
  pop.effect = el::ui::TooltipEffect::Dark;
  pop.disabled = disabled || hc_group->hasOpenMenu();
  pop.onReady = [hc_group, hc_id](std::function<void()> hide) {
    hc_group->activate(hc_id, std::move(hide));
  };
  pop.onHide = [hc_group, hc_id]() { hc_group->deactivate(hc_id); };
  pop.onPanelHoverChange = [hc_group, hc_id](bool ph) { hc_group->setPanelHovered(hc_id, ph); };
  return pop;
}

// 统一渲染标准树与插件分类树空态（已归档无匹配 / 暂无工作区）
void renderSidebarEmptyState(const std::shared_ptr<AppController>& ctrl,
                             const DshPalette& pal,
                             bool archived_only);

// 构造工作区折叠时清理自身及全部后代展开水位线的共享回调（通过 shared_ptr 共享父映射，避免 O(W^2) 拷贝）
inline std::function<void()> makeDropGroupWatermarksCallback(
    const std::shared_ptr<std::unordered_map<std::string, size_t>>& watermarks,
    el::State<uint64_t> wm_motion_key,
    const std::shared_ptr<const std::unordered_map<std::string, std::string>>& group_parent_map,
    std::string root_key) {
  return [watermarks, wm_motion_key, group_parent_map, root_key = std::move(root_key)]() mutable {
    bool erased = watermarks->erase(root_key) > 0;
    for (auto it = watermarks->begin(); it != watermarks->end();) {
      std::string cur = it->first;
      bool is_desc = false;
      for (int hop = 0; hop < 16; ++hop) {
        auto pit = group_parent_map->find(cur);
        if (pit == group_parent_map->end() || pit->second.empty()) break;
        if (pit->second == root_key) {
          is_desc = true;
          break;
        }
        cur = pit->second;
      }
      if (is_desc) {
        it = watermarks->erase(it);
        erased = true;
      } else {
        ++it;
      }
    }
    if (erased) wm_motion_key.set(wm_motion_key.peek() + 1u);
  };
}

void renderWorkspaceHoverCardContent(const std::shared_ptr<AppController>& ctrl,
                                     const WorkspaceGroup& group);

void renderSessionHoverCardContent(const std::shared_ptr<AppController>& ctrl,
                                   const DshPalette& pal,
                                   const SessionListRow& row,
                                   const ResolvedSessionStatus& st);

void renderSessionLeadingSlot(const DshPalette& pal, const SessionRowBadge& badge);

void renderSessionListRow(const std::shared_ptr<AppController>& ctrl,
                          const DshPalette& pal,
                          const SessionListRow& row,
                          const std::string& scope_key,
                          bool selected,
                          bool indented,
                          int tree_depth,
                          const std::shared_ptr<SidebarDragState>& drag,
                          const std::shared_ptr<HoverCardGroupState>& hc_group,
                          const std::shared_ptr<SidebarFlipTracker>& flip,
                          float flip_slot_y,
                          el::State<el::NodeRef> scroll_node,
                          const std::shared_ptr<SidebarScrollHandoff>& handoff,
                          const SidebarFrameCtx& frame_ctx);

void renderWorkspaceSectionHeader(const std::shared_ptr<AppController>& ctrl,
                                  const DshPalette& pal,
                                  const std::shared_ptr<HoverCardGroupState>& hc_group,
                                  const SidebarFrameCtx& frame_ctx);

void renderSidebarSearchResults(const std::shared_ptr<AppController>& ctrl,
                                const DshPalette& pal,
                                const std::wstring& filter,
                                const std::string& active_id,
                                const SidebarFrameCtx& frame_ctx);

void renderSearchResultItemRow(const std::shared_ptr<AppController>& ctrl,
                               const DshPalette& pal,
                               const SessionListRow& row,
                               bool selected,
                               const SidebarFrameCtx& frame_ctx);

void renderWorkspaceGroupRow(const std::shared_ptr<AppController>& ctrl,
                             const DshPalette& pal,
                             const WorkspaceGroup& group,
                             bool expanded,
                             bool is_active_ws,
                             const std::shared_ptr<SidebarDragState>& drag,
                             const std::shared_ptr<HoverCardGroupState>& hc_group,
                             const std::shared_ptr<SidebarFlipTracker>& flip,
                             float flip_slot_y,
                             std::function<void()> on_before_collapse,
                             const SidebarFrameCtx& frame_ctx,
                             const std::string& plugin_group_id = {},
                             int depth_override = -1,
                             const std::string* parent_key_override = nullptr);

void renderSessionOverflowButton(std::wstring_view label,
                                 float pad_left,
                                 std::function<void()> onClick);

// 共享工作区会话列表 + +5 水位线 + 展开其余按钮渲染（空白占位行不计入基础 5 条配额，供标准树与分类树复用）
void renderWorkspaceSessionItemsWithWatermark(
    const std::shared_ptr<AppController>& ctrl,
    const DshPalette& pal,
    const WorkspaceGroup& group,
    const std::string& active_id,
    const std::string& reveal_id,
    const std::shared_ptr<SidebarDragState>& drag,
    const std::shared_ptr<HoverCardGroupState>& hc_group,
    const std::shared_ptr<SidebarFlipTracker>& flip,
    const std::shared_ptr<std::unordered_map<std::string, size_t>>& watermarks,
    el::State<uint64_t> wm_motion_key,
    el::State<el::NodeRef> scroll_node,
    const std::shared_ptr<SidebarScrollHandoff>& handoff,
    const SidebarFrameCtx& frame_ctx,
    float& global_slot_y,
    std::string_view ovf_key_prefix = "ovf:",
    int depth_override = -1);

void renderSidebarSearchGroupShortcuts(const std::shared_ptr<AppController>& ctrl,
                                       const DshPalette& pal,
                                       std::wstring_view filter,
                                       const SidebarFrameCtx& frame_ctx);

void renderSidebarPluginGroupedTree(
    const std::shared_ptr<AppController>& ctrl,
    const DshPalette& pal,
    const std::string& full_mode_id,
    const std::shared_ptr<SidebarDragState>& drag,
    const std::shared_ptr<HoverCardGroupState>& hc_group,
    const std::shared_ptr<SidebarFlipTracker>& flip,
    const std::shared_ptr<std::unordered_map<std::string, size_t>>& watermarks,
    el::State<uint64_t> wm_motion_key,
    el::State<el::NodeRef> scroll_node,
    const std::shared_ptr<SidebarScrollHandoff>& handoff,
    const SidebarFrameCtx& frame_ctx);

}  // namespace dsh::ui
