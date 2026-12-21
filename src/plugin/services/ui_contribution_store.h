#pragma once

#include <nlohmann/json.hpp>

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace dsh::plugin {

// ---- 1) 侧栏工作区分组槽位模型（sidebar.workspace_groups，支持多插件具名并存） ----
struct SidebarGroupItem {
  std::string id;
  std::string label;
  std::string color;   // 可选 "#RRGGBB"，空或非法回退 12 色板 FNV-1a 同屏去重色
  std::string icon;    // 标准语义图标名（如 "grid"/"puzzle"）或 <=4KB 内联 SVG
  bool pinned = false;
  bool deletable = true;
  bool renamable = true;
  bool draggable = true;
  std::string badge;   // 可选附加短标签
};

struct SidebarGroupModeSnapshot {
  std::string plugin_id;
  std::string mode_id;          // 插件内唯一模式 ID，如 "default"
  std::string full_mode_id;     // 全局唯一键："plugin:<plugin_id>:<mode_id>"
  std::string label_zh;
  std::string label_en;
  std::string icon = "grid";
  std::string manage_page_id;   // 可选关联插件管理页 ID（用于视图菜单「管理分类…」）
  bool supports_drill = true;
  bool supports_nested_tree = true;
  bool supports_create = true;
  bool supports_reorder = true;
  bool supports_assign = true;
  bool from_cold_cache = false;
  uint64_t rev = 0;
  uint64_t acked_action_seq = 0;
  int priority = 0;
  int order = 0;
  uint64_t seq = 0;
  std::vector<SidebarGroupItem> groups;
  // 归属映射：优先按 workspace_id 查，次按归一化路径键 path_key 查
  std::unordered_map<std::string, std::string> assignments;
};

// ---- 2) 上下文菜单贡献项（menus，支持 0ms 本地 when 条件求值与双语切换） ----
struct ContributedMenuItem {
  std::string plugin_id;
  std::string menu_id;
  std::string slot;  // "workspace.context" | "session.context" | "sidebar.header_add" | "sidebar.view_options"
  std::string label_zh;
  std::string label_en;
  std::string icon;
  std::string when;
  std::string action_id;
  int order = 100;
  bool divided = false;
  bool danger = false;
  bool checked = false;
  bool disabled = false;
  bool from_manifest = false;
};

// ---- 3) 会话主区顶栏标签条模型（chat.header_bar） ----
struct HeaderBarItem {
  std::string id;
  std::string title;
  std::string icon;
  std::string status;     // "running" | "idle" | ""（会话标签状态圆点）
  std::string dot_color;  // 可选合法 #RRGGBB 状态点色
  std::string badge;
  std::string tooltip;
  bool running = false;
  bool active = false;
  bool closable = true;
  int priority = 0;
  int order = 0;
  uint64_t seq = 0;
};

struct HeaderBarAction {
  std::string id;
  std::string label;
  std::string icon;
  std::string tooltip;
};

struct HeaderBarSnapshot {
  std::string plugin_id;
  int priority = 100;
  int order = 0;
  uint64_t seq = 0;
  std::vector<HeaderBarItem> items;
  std::vector<HeaderBarAction> trailing_actions;
};

// ---- 4) 聊天区右上角悬浮状态卡模型（chat.corner_overlay） ----
struct CornerOverlayListItem {
  std::string id;
  std::string text;
  std::string status;  // "pending" | "in_progress" | "done" | "failed"
  std::string detail;
};

struct CornerOverlaySnapshot {
  std::string plugin_id;
  std::string overlay_id;
  std::string title;
  std::string summary;
  std::string badge;
  std::string icon;
  bool collapsed = false;
  std::vector<CornerOverlayListItem> items;
  std::vector<HeaderBarAction> actions;
  // 动态槽位注册表投影的全局排序键（dsh.slots.register）；旧 dsh.slots.contribute 快照项保持 0 与其原顺序
  int priority = 0;
  int order = 0;
  uint64_t seq = 0;
};

// ---- 5) 会话行微标模型（sidebar.session.badges） ----
struct SessionBadgeItem {
  std::string plugin_id;
  std::string session_id;
  std::string icon;
  std::string color;
  std::string tooltip;
  int priority = 0;
  int order = 0;
  uint64_t seq = 0;
};

// ---- 6) 动态输入框/消息动作按钮模型（composer.actions / message.actions） ----
struct DynamicActionItem {
  std::string plugin_id;
  std::string id;
  std::string slot;  // "composer" | "message"
  std::string label_zh;
  std::string label_en;
  std::string icon;
  std::string badge;
  std::string action_id;
  std::string prompt_template;
  std::string dock_tab_kind;
  bool active = false;
  bool disabled = false;
  int priority = 0;
  int order = 0;
  uint64_t seq = 0;
};

// ---- 7) 会话面板活动行尾控制动作模型（conversation.session.panel.activity.item.actions） ----
struct SessionPanelActivityActionItem {
  std::string plugin_id;
  std::string activity_id;  // 对应活动分区 ID（如 "subagents" / 自定义活动 ID）
  std::string id;
  std::string label_zh;
  std::string label_en;
  std::string icon;
  std::string tooltip_zh;
  std::string tooltip_en;
  std::string action_id;
  int order = 100;
  bool disabled = false;
  int priority = 0;
  uint64_t seq = 0;
};

// ---- 8) 侧栏工作区区头动作插槽模型（sidebar.workspaces.header.action） ----
struct WorkspaceHeaderActionItem {
  std::string plugin_id;
  std::string id;
  std::string label_zh;
  std::string label_en;
  std::string icon;
  std::string tooltip_zh;
  std::string tooltip_en;
  std::string action_id;
  int order = 100;
  bool disabled = false;
  int priority = 0;
  uint64_t seq = 0;
};

// ---- 9) 工作区标记插槽模型（workspace.mark，供工作区行与空态展示插件标识） ----
struct WorkspaceMarkItem {
  std::string plugin_id;
  std::string icon;
  std::string badge;
  std::string color;
  std::string tooltip_zh;
  std::string tooltip_en;
  int priority = 0;
  int order = 0;
  uint64_t seq = 0;
};

// 线程安全的外部插件原生 UI 贡献存储：
// - UI 帧 O(1) 读取不可变快照；
// - 入口强制轻量配额护栏防止异常插件 DoS；
// - 支持 sidebar.workspace_groups 的冷启动只读镜像缓存与单调 actionSeq 乐观拖拽投影。
class UiContributionStore {
public:
  // 单插件防 DoS 硬上限
  static constexpr size_t kMaxGroupsPerPlugin = 100;
  static constexpr size_t kMaxMenusPerPlugin = 50;
  static constexpr size_t kMaxHeaderItemsPerPlugin = 100;
  static constexpr size_t kMaxOverlayItemsPerPlugin = 100;
  static constexpr size_t kMaxAssignmentsPerPlugin = 5000;
  static constexpr size_t kMaxInlineSvgBytes = 4096;

  UiContributionStore() = default;

  // 配置冷启动侧栏分组镜像缓存路径（$DSH_HOME/dsh-native/cache/sidebar-groups.json）并尝试加载
  void configureCacheDir(const std::filesystem::path& native_data_dir);

  // 单调递增槽位动作序号（用于与插件 ackedActionSeq 对齐消除乐观拖拽回弹）
  uint64_t nextActionSeq() noexcept { return action_seq_.fetch_add(1, std::memory_order_relaxed) + 1; }

  // 供 UI 帧判断是否需要重绘
  uint64_t generation() const noexcept { return gen_.load(std::memory_order_acquire); }

  // 合并应用插件通过 notifications/dsh/contribution_changed 推送的增量或全量载荷
  void applyContributionPayload(std::string_view plugin_id, const nlohmann::json& payload);

  // 注册/更新插件清单中声明的静态菜单项
  void setManifestMenus(std::string_view plugin_id, const std::vector<ContributedMenuItem>& items);

  // 插件停用、卸载或异常退出时一键注销该插件全部在线贡献项
  void removePlugin(std::string_view plugin_id);

  // 标记某插件已完成首次上线（丢弃其冷启动只读镜像缓存占位）
  void clearColdCacheForPlugin(std::string_view plugin_id);

  // ---- 乐观拖拽投影（仅作用于当前活跃侧栏分组模式，收到 ackedActionSeq >= seq 或超时 3s 自动退场） ----
  void applyOptimisticAssign(std::string_view full_mode_id,
                             const std::vector<std::string>& target_keys,
                             std::string_view group_id,
                             uint64_t action_seq);
  void applyOptimisticReorder(std::string_view full_mode_id,
                              const std::vector<std::string>& ordered_group_ids,
                              uint64_t action_seq);
  void clearOptimistic(std::string_view full_mode_id);

  // ---- 只读查询接口（供 el::ui 渲染帧 O(1)/轻量读取） ----
  std::vector<SidebarGroupModeSnapshot> listSidebarGroupModes() const;
  std::optional<SidebarGroupModeSnapshot> findSidebarGroupMode(std::string_view full_mode_id) const;

  std::vector<ContributedMenuItem> listMenus(std::string_view slot) const;
  std::vector<HeaderBarSnapshot> listHeaderBars() const;
  std::vector<CornerOverlaySnapshot> listCornerOverlays() const;
  bool hasAnySessionBadges() const;
  std::vector<SessionBadgeItem> sessionBadgesFor(std::string_view session_id) const;
  std::vector<DynamicActionItem> listDynamicActions(std::string_view slot) const;
  std::vector<SessionPanelActivityActionItem> sessionPanelActivityActions(std::string_view activity_id) const;
  std::vector<WorkspaceHeaderActionItem> listWorkspaceHeaderActions() const;
  bool hasAnyWorkspaceMarks() const;
  std::vector<WorkspaceMarkItem> workspaceMarksFor(std::string_view workspace_id,
                                                   std::string_view path_key) const;

  // 解析工作区归属分组 ID（优先 workspace_id，次 path_key；空串表示未分类）
  static std::string resolveWorkspaceGroup(const SidebarGroupModeSnapshot& snap,
                                           std::string_view workspace_id,
                                           std::string_view path_key);

  // 校验并清理内联 SVG / 颜色字段
  static std::string sanitizeIconField(std::string_view raw);
  static std::string sanitizeColorHex(std::string_view raw);

private:
  struct OptimisticOverlay {
    uint64_t pending_seq = 0;
    int64_t created_ms = 0;
    bool has_reorder = false;
    std::vector<std::string> ordered_ids;
    std::unordered_map<std::string, std::string> assign_overrides;  // key -> group_id ("" 表示移除)
  };

  struct PluginContributions {
    std::vector<SidebarGroupModeSnapshot> sidebar_modes;
    std::vector<ContributedMenuItem> manifest_menus;
    std::vector<ContributedMenuItem> dynamic_menus;
    std::optional<HeaderBarSnapshot> header_bar;
    std::vector<CornerOverlaySnapshot> corner_overlays;
    std::unordered_map<std::string, std::vector<SessionBadgeItem>> session_badges;
    std::vector<DynamicActionItem> dynamic_actions;
    std::vector<SessionPanelActivityActionItem> session_panel_activity_actions;
    std::vector<WorkspaceHeaderActionItem> workspace_header_actions;
    // 动态槽位注册表（dsh.slots.register）的投影，与上面的旧快照字段分开存放：两套 API 互不清空
    std::vector<DynamicActionItem> registered_dynamic_actions;
    std::vector<SessionPanelActivityActionItem> registered_activity_actions;
    std::vector<WorkspaceHeaderActionItem> registered_header_actions;
    std::vector<CornerOverlaySnapshot> registered_corner_overlays;
    std::unordered_map<std::string, std::vector<WorkspaceMarkItem>> workspace_marks;
    // 上述座位之外的现有 UI 座位（chat.header_bar / sidebar.session.badges / workspace.mark /
    // sidebar.workspace_groups）的动态注册投影；同样与旧快照字段分开存放
    std::optional<HeaderBarSnapshot> registered_header_bar;
    std::vector<SessionBadgeItem> registered_session_badges;
    std::unordered_map<std::string, std::vector<WorkspaceMarkItem>> registered_workspace_marks;
    std::vector<SidebarGroupModeSnapshot> registered_sidebar_modes;
  };

  static SidebarGroupModeSnapshot applyOptimisticOverlay(SidebarGroupModeSnapshot base,
                                                         const OptimisticOverlay& ov);
  void recomputeHasWorkspaceMarksLocked() noexcept;
  void loadColdCacheLocked();
  void persistColdCacheLocked() const;

  mutable std::mutex mu_;
  std::atomic<uint64_t> gen_{1};
  std::atomic<uint64_t> action_seq_{0};
  std::atomic<bool> has_workspace_marks_{false};
  std::filesystem::path cache_file_;
  std::vector<std::string> plugin_order_;
  std::unordered_map<std::string, PluginContributions> live_;
  std::unordered_map<std::string, std::vector<SidebarGroupModeSnapshot>> cold_cache_;
  std::unordered_map<std::string, OptimisticOverlay> optimistic_;
};

}  // namespace dsh::plugin
