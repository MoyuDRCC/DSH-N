#pragma once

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

// 将半透明前景色（如 bg_hover）与不透明底色（如 bg_sidebar）按源覆盖合成，避免渐隐遮罩半透明漏字
inline el::Color compositeOver(el::Color fg, el::Color bg) noexcept {
  const uint32_t a = fg.a();
  if (a == 0u) return bg;
  if (a == 255u) return fg;
  const float alpha = static_cast<float>(a) / 255.f;
  const auto blend = [alpha](uint32_t f, uint32_t b) -> uint32_t {
    return static_cast<uint32_t>(
        std::clamp(static_cast<float>(f) * alpha + static_cast<float>(b) * (1.f - alpha) + 0.5f, 0.f, 255.f));
  };
  return el::Color((0xFFu << 24) | (blend(fg.r(), bg.r()) << 16) | (blend(fg.g(), bg.g()) << 8) |
                   blend(fg.b(), bg.b()));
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
  std::unordered_set<std::string> open_menu_ids;
  std::unordered_set<std::string> frame_alive_menus;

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
      el::requestCompose();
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
    el::requestCompose();
    return true;
  }
};

// 列表行动画追踪器（对齐原版 AnimatedRows：首次交互后激活，保留行 200ms ease-out 滑移、新增行 100ms ease-out 淡入）
struct SidebarFlipTracker {
  struct RowMotion {
    float dy = 0.f;
    float opacity = 1.f;
  };
  struct ActiveMove {
    float from_dy = 0.f;
    double start_ms = 0.0;
  };
  static constexpr double kGlideDurationMs = 200.0;
  static constexpr double kFadeDurationMs = 100.0;

  std::string last_reset_key;
  bool suppress = false;
  bool initialized = false;
  bool armed = false;  // 对齐原版 AnimatedRows.armed：首次用户交互后再启用行动画，避免冷启动跳动
  std::unordered_map<std::string, float> prev_slot_y;
  std::unordered_map<std::string, float> curr_slot_y;
  std::unordered_map<std::string, ActiveMove> moves;
  std::unordered_map<std::string, double> fade_in_start;

  void arm() noexcept { armed = true; }

  void resetMotion() {
    prev_slot_y.clear();
    curr_slot_y.clear();
    moves.clear();
    fade_in_start.clear();
    initialized = false;
  }

  void beginFrame(std::string_view reset_key, bool suppress_motion) {
    suppress = suppress_motion;
    curr_slot_y.clear();
    if (last_reset_key != reset_key) {
      last_reset_key = std::string(reset_key);
      resetMotion();
    } else if (suppress) {
      moves.clear();
      fade_in_start.clear();
    }
  }

  RowMotion stepRow(const std::string& key, float slot_y, double now_ms) {
    // 防止同帧重复 key 覆盖前值导致相邻两帧 slot_y 互搏振荡
    if (curr_slot_y.contains(key)) return {0.f, 1.f};
    curr_slot_y[key] = slot_y;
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
      if (auto pit = prev_slot_y.find(key); pit != prev_slot_y.end()) {
        const float diff = pit->second - slot_y;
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

    if (moves.contains(key) || fade_in_start.contains(key)) el::requestCompose();
    return {cur_dy, cur_op};
  }

  void endFrame() {
    prev_slot_y.swap(curr_slot_y);
    curr_slot_y.clear();
    initialized = true;
    for (auto it = moves.begin(); it != moves.end();) {
      if (!prev_slot_y.contains(it->first)) it = moves.erase(it);
      else ++it;
    }
    for (auto it = fade_in_start.begin(); it != fade_in_start.end();) {
      if (!prev_slot_y.contains(it->first)) it = fade_in_start.erase(it);
      else ++it;
    }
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
    el::NodeRef node;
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
  std::wstring preview_title;
  DshIcon preview_icon = DshIcon::FolderClosed;
  std::string drop_target_id;
  std::string drop_group_id;  // 拖放工作区命中分类头或跨分类工作区时的目标分类 ID
  bool drop_after = false;
  std::vector<RowEntry> rows;

  void beginFrame() { rows.clear(); }

  void registerRow(Kind k,
                   std::string id,
                   std::string scope,
                   std::string parent,
                   bool pinned,
                   bool can_manage,
                   el::NodeRef node,
                   std::string group_id = {}) {
    rows.push_back(
        {k, std::move(id), std::move(scope), std::move(parent), std::move(group_id), pinned, can_manage, node});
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

    const RowEntry* first_entry = nullptr;
    el::Rect first_rect{};
    const RowEntry* last_entry = nullptr;
    el::Rect last_rect{};
    bool matched = false;

    for (const auto& entry : rows) {
      if (entry.kind != kind) continue;
      if (kind == Kind::Workspace) {
        if (!entry.can_manage) continue;
        if (!cross_group_mode && entry.parent_key != drag_parent_key) continue;
      } else if (kind == Kind::Category) {
        if (!entry.can_manage || entry.pinned != drag_pinned) continue;
      } else {
        if (entry.scope_key != scope_key || entry.pinned != drag_pinned) continue;
      }
      el::Rect r{};
      if (!entry.node.valid() || !el::nodeRect(entry.node, &r) || r.h <= 0.f) continue;

      if (!first_entry || r.y < first_rect.y) {
        first_entry = &entry;
        first_rect = r;
      }
      if (!last_entry || r.bottom() > last_rect.bottom()) {
        last_entry = &entry;
        last_rect = r;
      }
      if (window_y >= r.y && window_y <= r.bottom()) {
        matched = true;
        if (entry.id != drag_id) {
          next_target = entry.id;
          next_group = entry.group_id;
          next_after = (window_y >= r.y + r.h * 0.5f);
        }
        break;
      }
    }

    if (!matched) {
      if (first_entry && window_y < first_rect.y && first_entry->id != drag_id) {
        next_target = first_entry->id;
        next_group = first_entry->group_id;
        next_after = false;
      } else if (last_entry && window_y > last_rect.bottom() && last_entry->id != drag_id) {
        next_target = last_entry->id;
        next_group = last_entry->group_id;
        next_after = true;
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

ResolvedSessionStatus resolveSessionStatus(const std::shared_ptr<AppController>& ctrl,
                                           const SessionListRow& row);

void renderWorkspaceHoverCardContent(const std::shared_ptr<AppController>& ctrl,
                                     const WorkspaceGroup& group);

void renderSessionHoverCardContent(const std::shared_ptr<AppController>& ctrl,
                                   const DshPalette& pal,
                                   const SessionListRow& row,
                                   const ResolvedSessionStatus& st);

void renderSessionLeadingSlot(const DshPalette& pal, const ResolvedSessionStatus& st);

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
                          const std::shared_ptr<SidebarScrollHandoff>& handoff);

void renderSearchResultItemRow(const std::shared_ptr<AppController>& ctrl,
                               const DshPalette& pal,
                               const SessionListRow& row,
                               bool selected);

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
                             const std::string& plugin_group_id = {});

void renderSessionOverflowButton(std::wstring_view label,
                                 float pad_left,
                                 std::function<void()> onClick);

void renderSidebarSearchGroupShortcuts(const std::shared_ptr<AppController>& ctrl,
                                       const DshPalette& pal,
                                       std::wstring_view filter);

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
    const std::shared_ptr<SidebarScrollHandoff>& handoff);

}  // namespace dsh::ui
