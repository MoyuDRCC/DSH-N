#pragma once

#include <nlohmann/json.hpp>

#include <cstdint>
#include <filesystem>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace dsh::plugin {

// 当前宿主运行平台标识（用于解析 .dshn 包内 bin/<platform>/ 原生可执行文件）
inline std::string currentPlatformKey() {
#if defined(_WIN32)
  return "win-x64";
#else
  return "linux-x64";
#endif
}

struct PluginNavPageDecl {
  std::string page_id;
  std::string title_zh;
  std::string title_en;
  std::string icon_svg;
  std::string entry = "index.html";
  bool default_pinned = true;
};

struct PluginDockTabDecl {
  std::string kind;
  std::string title_zh;
  std::string title_en;
  std::string entry = "index.html";
};

struct PluginOverlayDecl {
  std::string overlay_id;
  std::string title_zh;
  std::string title_en;
  std::string entry = "index.html";
  int width = 760;
  int height = 560;
};

struct PluginMenuDecl {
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
};

// 外部插件声明式操作按钮槽位（composer_actions / message_actions）
struct PluginActionSlotDecl {
  std::string id;
  std::string label_zh;
  std::string label_en;
  std::string icon;
  std::string prompt_template;
  std::string dock_tab_kind;
  std::string action_id;  // 点击后向插件投递 slot_action（支持动态逻辑）
};

struct PluginRuntimeDecl {
  std::string type;                  // "" | "native" | "script"；"command"/未知类型在预检阶段被拒绝
  std::string activation = "eager";  // "eager" | "on_demand"
  std::unordered_map<std::string, std::string> binaries;
  std::string entry;                 // script 模式入口脚本（相对包根，如 "main.js"）
  std::string command;
  std::vector<std::string> args;
  std::vector<std::pair<std::string, std::string>> env;
  std::vector<std::string> capabilities;
  std::vector<std::string> subscribe_events;
  std::vector<std::string> hooks;    // 订阅的 Agent Hook 名称（需配合 agent_hooks 能力）
};

enum class PluginSource : uint8_t {
  Builtin,  // 编译期内建 C++ 插件
  Bundle,   // $DSH_HOME/plugins/<id>/plugin.json 外部目录包
};

enum class ConfigFieldKind : uint8_t {
  Bool,
  Int,
  String,
  Select,
  SecretRef,   // 关联 CredentialStore 凭据引用名
  StringList,
};

struct ConfigFieldSpec {
  std::string key;
  std::string title_zh;
  std::string title_en;
  std::string desc_zh;
  std::string desc_en;
  ConfigFieldKind kind = ConfigFieldKind::String;
  nlohmann::json default_value;
  int64_t min_int = 0;
  int64_t max_int = 0;
  std::vector<std::pair<std::string, std::string>> options;     // value -> zh label
  std::vector<std::pair<std::string, std::string>> options_en;  // value -> en label (optional)
};

struct PluginComponentInfo {
  std::string kind;        // "tool" | "command" | "skill" | "world" | "service" | "hook"
  std::string id;          // 组件唯一标识，如工具名或 /命令
  std::string detail;      // 简短功能说明（英文或默认说明）
  bool enabled = true;     // 单组件开关状态
  bool toggleable = true;  // 是否支持单组件独立开关（world/service 宿主基础项为 false）
  std::string detail_zh;   // 可选中文说明（为空时回退 detail）
  bool has_config_page = false;  // 是否支持点击进入子组件专属配置页（RowDetail）
};

struct PluginManifest {
  std::string id;                       // 唯一插件标识，如 "auto-review" / "forge"
  std::string package_name;             // 完整包名
  std::string version = DSH_APP_VERSION;  // 插件版本号（内置插件与主程序同步）
  std::string author;                   // 插件作者（外部扩展包可选）
  std::string name_zh;
  std::string name_en;
  std::string desc_zh;
  std::string desc_en;
  std::string detail_zh;                // 详情页 Markdown 说明（中文）
  std::string detail_en;                // 详情页 Markdown 说明（英文）
  std::string icon = "puzzle";          // 矢量图标名或 SVG data URI
  PluginSource source = PluginSource::Builtin;
  bool experimental = false;            // 是否展示“实验性”徽标
  bool listed_by_default = true;        // true = 主列表常驻；false = 归入“更多”列表（启用后浮出至主列表）
  bool hidden_from_manager = false;     // true = 内部宿主模块（如 ssh / action-cards），不在插件管理页展示
  bool hidden_until_enabled = false;    // true 表示默认不展示（listedByDefault:false），未启用前在主列表与更多列表均隐藏
  bool on_demand_official = false;      // true 表示官方按需扩展（如 subagent-codex / subagent-claude-code）
  bool official_connector = false;      // true = 官方应用连接器（内置托管但需显式安装，受三态护栏保护）
  bool default_enabled = false;
  bool user_toggleable = false;         // true = 即使 default_enabled=true 仍允许用户在插件管理页手动启停
  std::vector<std::string> depends_on;  // 依赖的插件 id
  std::vector<ConfigFieldSpec> config_schema;
  std::vector<PluginComponentInfo> declared_components;  // 静态声明组件（未启用时亦可在详情页预览与开关）
  PluginRuntimeDecl runtime;                             // 外部包运行入口（原生 C++ 二进制或通用外部命令）
  std::string ui_web_root = "web";                       // 外部包静态前端目录（相对包根）
  std::vector<PluginNavPageDecl> nav_pages;              // 声明的左侧栏独立页面
  std::vector<PluginDockTabDecl> dock_tabs;              // 声明的右侧 Dock 标签页
  std::vector<PluginOverlayDecl> overlays;               // 声明的独立 WebView 浮窗
  std::vector<PluginMenuDecl> menus;                     // 声明的静态菜单贡献项
  std::vector<PluginActionSlotDecl> composer_actions;    // 声明式输入框操作按钮
  std::vector<PluginActionSlotDecl> message_actions;     // 声明式消息操作按钮
};

// 插件清单声明的宿主版本要求（从原始 plugin.json 读取；engines.dsh 优先于 dsh peerDependencies）
struct PluginHostRequirement {
  bool has_engines_dsh = false;                               // 存在 engines.dsh（单独决定，忽略 peerDependencies）
  std::string engines_dsh;                                    // engines.dsh 原文（语义化范围）
  std::vector<std::pair<std::string, std::string>> dsh_peers;  // 仅 DSH 包（@deepseek-ai/dsh 与 @deepseek-ai/dsh-*）的 peerDependencies
  std::string invalid_reason;                                 // 非空 = 声明字段无法校验（按不兼容拒绝）
};

// 宿主版本兼容性预检结果（evaluatePluginCompatibility 语义）
struct PluginHostCompatibility {
  bool declared = false;                     // 清单声明了宿主版本要求
  bool compatible = true;                    // 当前宿主可加载（满足要求，或命中精确版本豁免）
  bool exempted = false;                     // 命中 compatibility.json 的精确 id@version 豁免
  nlohmann::json unmet = nlohmann::json::object();  // 仅未满足项：字段名 -> 声明范围
  std::string warning;                       // 不满足或声明无法校验时的结构化诊断
};

// .dshn 安装包预检摘要（用于安装弹窗确认与 CLI inspect）
struct PackagePreviewInfo {
  PluginManifest manifest;
  std::string current_platform;
  bool platform_supported = true;
  bool already_installed = false;
  std::string installed_version;
  PluginHostCompatibility host_compatibility;
  std::string runtime_diagnostic;  // 非空 = runtime.type 非受支持插件运行时（command 仅为 MCP 声明，其他未知类型同样拒绝）
};

enum class PluginState : uint8_t {
  Disabled,
  Active,
  Failed,
  BlockedByDependency,
};

struct PluginRuntimeInfo {
  PluginManifest manifest;
  PluginState state = PluginState::Disabled;
  bool enabled_intent = false;
  nlohmann::json current_config = nlohmann::json::object();
  nlohmann::json user_config = nlohmann::json::object();
  std::string last_error;
  std::filesystem::path bundle_dir;
  std::vector<PluginComponentInfo> components;  // 活跃期间或静态声明的工具/命令/技能/服务组件
  bool installed = true;                        // 官方连接器三态标志（未安装时拒绝激活）
  PluginHostCompatibility host_compatibility;  // 当前宿主版本兼容性（含精确版本豁免）
  std::string last_good_version;                // 非空表示可通过 rollbackBundle 回滚到该版本
  std::string runtime_diagnostic;               // 非空 = runtime.type 不受支持（command 仅为 MCP server 声明）
};

// 插件管理页与两个推荐目录共用：hidden_until_enabled 只有在启用意图或实际激活后才可见。
inline bool isVisibleInPluginsPage(const PluginRuntimeInfo& p) noexcept {
  if (p.manifest.hidden_from_manager) return false;
  return !(p.manifest.hidden_until_enabled && p.state != PluginState::Active && !p.enabled_intent);
}

// 个性化页面规划目录沿用页面可见性，仅跳过尚未安装的官方连接器。
inline bool isListedInPersonalizedPagesCatalog(const PluginRuntimeInfo& p) noexcept {
  return isVisibleInPluginsPage(p) && !(p.manifest.official_connector && !p.installed);
}

// 可选插件是否在插件管理页有入口（实验性/按需官方；连接器单独列出）。
inline bool isOptionalPluginListed(const PluginRuntimeInfo& p) noexcept {
  if (p.manifest.official_connector || p.manifest.source != PluginSource::Builtin) return false;
  if (!(p.manifest.experimental || p.manifest.on_demand_official)) return false;
  return isVisibleInPluginsPage(p);
}

// 更新（必须为新版本）与回滚（切回 last-good）的结果
struct PluginUpdateInfo {
  std::string id;
  std::string from_version;
  std::string to_version;
};

// EventBus 通知：插件即将停用（供 UiPluginHost 先行卸载 UI 槽位并回退活跃页面）
struct PluginWillDisableEvent {
  std::string plugin_id;
};

// EventBus 通知：插件运行状态发生变更
struct PluginStateChangedEvent {
  std::string plugin_id;
  PluginState state = PluginState::Disabled;
};

// EventBus 通知：原生插件向活跃 WebView 页面推送实时事件
struct PluginUiEventNotice {
  std::string plugin_id;
  std::string topic;
  nlohmann::json payload = nlohmann::json::object();
};

// EventBus 通知：桌面端明暗主题或语言变更（供统一 UI 网关与外部插件同步）
struct PluginUiContextChangedEvent {
  bool dark_theme = false;
  bool english = false;
};

// EventBus 通知：宿主状态主题变更（按插件 subscribe_events 过滤转发至 notifications/dsh/host_event）
struct PluginHostEventNotice {
  std::string topic;
  nlohmann::json payload = nlohmann::json::object();
};

// EventBus 通知：外部插件推送了新的原生 UI 槽位贡献快照（驱动桌面端即时重绘）
struct PluginContributionChangedEvent {
  std::string plugin_id;
};

}  // namespace dsh::plugin
