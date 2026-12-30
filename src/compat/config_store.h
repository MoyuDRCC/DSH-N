#pragma once

#include "base/result.h"
#include "compat/compaction_config.h"

#include <nlohmann/json.hpp>

#include <cstdint>
#include <filesystem>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace dsh::compat {

// 桌面操控插件（computer-use / ui-cua）的跨平台默认启用态：Windows 默认启用，非 Windows 默认关闭
#ifdef _WIN32
inline constexpr bool kDefaultCuaEnabled = true;
#else
inline constexpr bool kDefaultCuaEnabled = false;
#endif

struct RetryPolicyConfig {
  std::string mode;  // "" (继承默认) | "normal" | "always"
  std::optional<int> max_retries;
  std::vector<std::string> retryable_codes;  // 空表示继承默认错误码列表
  std::optional<int> initial_delay_ms;
  std::optional<int> max_delay_ms;
  std::optional<double> jitter_ratio;

  bool isInherited() const noexcept { return mode.empty(); }
};

struct ModelBadge {
  std::string tone = "neutral";  // "neutral" | "info" | "success" | "warning"
  std::string text;              // 固定文本（服务端直接传 string 时）
  std::unordered_map<std::string, std::string> text_i18n;  // 多语言映射（至少含 "en"）

  bool empty() const noexcept { return text.empty() && text_i18n.empty(); }

  std::string resolve(bool english) const {
    if (!text.empty()) return text;
    if (!english) {
      if (auto it = text_i18n.find("zh"); it != text_i18n.end() && !it->second.empty()) return it->second;
      if (auto it = text_i18n.find("zh-cn"); it != text_i18n.end() && !it->second.empty()) return it->second;
    }
    if (auto it = text_i18n.find("en"); it != text_i18n.end() && !it->second.empty()) return it->second;
    return {};
  }
};

struct OpenAiCompatConfig {
  std::string prompt_cache_key_mode;  // "" (继承/默认 auto) | "auto" | "enabled" | "disabled"
  std::optional<bool> requires_non_null_assistant_content;
  std::optional<bool> requires_tools_with_tool_history;

  bool isDefault() const noexcept {
    return prompt_cache_key_mode.empty() &&
           !requires_non_null_assistant_content.has_value() &&
           !requires_tools_with_tool_history.has_value();
  }
};

struct ModelDefinition {
  std::string id;
  std::string name;
  int64_t context_window = 0;  // <=0 表示继承提供商默认值
  int max_tokens = 0;          // <=0 表示继承提供商默认值
  std::vector<std::string> input_modalities;  // e.g. {"text", "image"}
  // DeepSeek Messages 动态能力（/models api_capabilities.anthropic_messages）
  std::string system_prompt_update;  // "" (leading-only) | "in-history" | "leading-only"
  std::string tool_update;           // "" (leading-only) | "in-history" | "addition-only" | "leading-only"
  std::optional<ModelBadge> badge;   // 服务端下发模型选择器徽章（client_metadata["deepseek-harness"].badge）
  // 是否显式配置了推理等级开关（区分未声明继承与显式关闭）
  bool reasoning_efforts_specified = false;
  bool has_reasoning_efforts = false;
  // (level -> wire spelling; empty wire spelling means supported 'off' / omit field)
  std::vector<std::pair<std::string, std::string>> reasoning_efforts;
};

// 模型级覆盖（providers.<id>.modelOverrides.<modelId>）：仅保存显式声明的字段
struct ModelOverride {
  std::string name;                              // 空表示未覆盖
  int64_t context_window = 0;                    // <=0 表示未覆盖
  int max_tokens = 0;                            // <=0 表示未覆盖
  std::vector<std::string> input_modalities;     // 空表示未覆盖
  bool disable_reasoning = false;                // reasoningEfforts 可为 false（关闭思考等级）
  bool reasoning_efforts_specified = false;      // reasoningEfforts 以映射声明（可为空映射）
  std::vector<std::pair<std::string, std::string>> reasoning_efforts;  // 等级 -> wire 拼写（空串表示 null）
};

// thinkingBudgets：各思考等级的可选 token 预算
struct ThinkingBudgets {
  std::optional<int64_t> minimal;
  std::optional<int64_t> low;
  std::optional<int64_t> medium;
  std::optional<int64_t> high;
  bool empty() const noexcept { return !minimal && !low && !medium && !high; }
};

struct ModelRouteProfile {
  std::string provider_id;      // e.g. "k40", "google", "openai", "deepseek-official"
  std::string display_name;
  std::string protocol;         // "openai-completions" | "openai-responses" | "anthropic-messages" | "google-generative-ai" | "deepseek-messages"
  // 配置中是否显式写了 api:（loader 仅在显式声明时置 true）。协议缺省时 protocol 仍是兼容默认 "openai-completions"，
  // 运行时据此区分：true 用显式 protocol 覆盖目录路由；false 时内置目录路由按各模型目录协议，写回器也据此决定是否输出 api:。
  bool api_explicit = false;
  std::string base_url;
  std::string api_key_env;      // Credential ref name, e.g. "GEMINI_API_KEY"
  std::string thinking_format;  // 支持的思考格式（如 "deepseek"|"openai"|"qwen"|"zai" 等）
  RetryPolicyConfig retry_policy;
  OpenAiCompatConfig compat;    // OpenAI 协议兼容选项
  // 高级路由字段（空 / nullopt 表示未配置，由 llm 消费方按默认语义处理）
  std::vector<std::pair<std::string, std::string>> headers;  // 保序请求头
  std::vector<std::pair<std::string, ModelOverride>> model_overrides;  // 保序模型级覆盖（key = 模型 id）
  ThinkingBudgets thinking_budgets;
  std::string cache_retention;  // ""(未设置) | "none" | "short" | "long"
  std::string transport;        // ""(未设置) | "sse" | "websocket" | "websocket-cached" | "auto"
  std::optional<int64_t> timeout_ms;
  int request_image_max_dimension = 0;  // 第三方路由请求图片单边像素上限（<=0 采用默认 2000px）
  bool is_catalog = false;      // 内置第三方目录提供商标识（区分自定义标签）
  bool models_overridden = false;
  std::vector<ModelDefinition> models;
};

struct McpServerConfig {
  std::string name;
  std::string transport;        // "stdio" | "http" | "sse" | "streamable-http"
  std::string command;          // stdio executable
  std::vector<std::string> args;
  std::string cwd;              // stdio 可选工作目录
  std::string url;              // http/sse endpoint
  std::vector<std::pair<std::string, std::string>> env;
  std::vector<std::pair<std::string, std::string>> headers;  // 自定义 HTTP/SSE 请求头
  std::string auth_mode;        // "" | "none" | "oauth"
  std::string oauth_credential_key;
  std::string oauth_client_id;
  std::vector<std::string> oauth_scopes;
  int64_t tool_call_timeout_ms = 60'000;  // 单次 MCP 工具调用超时（毫秒，默认 60s）
  std::string tool_loading = "eager";     // "eager" | "on-demand"
  bool disabled = false;
  bool inherited = false;                 // 是否来自 $DSH_HOME/cordis.patch.yml 继承层（不可删除，仅可覆写/开关）
  bool uneditable = false;                // 含 !!js / 缺失 serverName / 非受支持传输时标为不可编辑，写回字节级原样保留
  // 原位保留 cordis.patch.yml 行身份（如 mcp-server-<name> 与其模块名）
  std::string cordis_row_id;
  std::string cordis_module_name;
  std::vector<std::string> preserved_yaml_lines;  // 可编辑行中未管辖的 config/oauth 原始 YAML 子块（相对缩进 0）
  std::string raw_uneditable_block;               // uneditable 行的原始 YAML 整块文本（绝不误改或误删）
};

struct McpPatchSnapshot {
  std::vector<McpServerConfig> rows;
  std::string revision;
};

struct LspServerConfig {
  std::string language_id;
  std::string command;
  std::vector<std::string> args;
};

struct PluginSavedState {
  std::optional<bool> installed;
  std::optional<bool> enabled;
  nlohmann::json config = nlohmann::json::object();
};

// ---- 辅助模型共享选择器配置（来源：cordis.patch.yml 的 auxiliary-model* / translator 行） ----

// 任务/共享行选择模型的四种含义：Default 表示沿用任务声明策略（仅任务行），Automatic 仅共享行使用。
enum class AuxiliaryModelChoiceKind : uint8_t { Default, Automatic, Primary, Auxiliary, Exact };

struct AuxiliaryModelRoute {
  std::string provider;
  std::string model;
  bool operator==(const AuxiliaryModelRoute&) const = default;
};

struct AuxiliaryModelChoice {
  AuxiliaryModelChoiceKind kind = AuxiliaryModelChoiceKind::Default;
  std::string provider;  // 仅 Exact 有效
  std::string model;     // 仅 Exact 有效
  bool operator==(const AuxiliaryModelChoice&) const = default;
};

struct AuxiliaryModelSharedConfig {
  AuxiliaryModelChoice model{AuxiliaryModelChoiceKind::Automatic, {}, {}};
  std::optional<std::string> reasoning_effort;
  std::vector<AuxiliaryModelRoute> candidates;
  bool candidates_configured = false;  // 区分“未配置用默认候选”与“显式空候选”
  bool operator==(const AuxiliaryModelSharedConfig&) const = default;
};

struct AuxiliaryModelTaskConfig {
  AuxiliaryModelChoice model;  // Default = 沿用任务声明策略
  std::optional<std::string> reasoning_effort;
  bool operator==(const AuxiliaryModelTaskConfig&) const = default;
};

struct AuxiliaryModelSettings {
  AuxiliaryModelSharedConfig shared;
  std::unordered_map<std::string, AuxiliaryModelTaskConfig> tasks;
};

// 单行辅助模型编辑：model 有值表示更换模型（同时清除该行等级覆盖）；等级编辑只改等级。
struct AuxiliaryRowEdit {
  std::optional<AuxiliaryModelChoice> model;
  std::optional<std::string> reasoning_effort;  // 非空字符串；nullopt 表示不改
  bool clear_reasoning_effort = false;
};

struct AuxiliaryRowView {
  std::string ns;  // "auxiliary-model" | "auxiliary-model-<task>"
  std::string revision;
  AuxiliaryModelChoice model;
  std::optional<std::string> reasoning_effort;
};

struct AuxiliaryRowsSnapshot {
  AuxiliaryModelSettings settings;
  std::string shared_revision;
  std::unordered_map<std::string, std::string> task_revisions;
};

struct AuxiliaryWriteResult {
  AuxiliaryModelSettings settings;
  AuxiliaryRowView row;
};

// 计算一行辅助模型配置的规范 revision；task 为空表示任务行沿用声明默认（未覆盖）。
std::string auxiliaryRowRevision(std::string_view ns,
                                 const AuxiliaryModelSharedConfig& shared,
                                 const AuxiliaryModelTaskConfig* task);

struct NativeUiConfig {
  bool dark_theme = true;
  std::string language = "zh-CN";
  std::string font_size = "14";          // 正文字号（px，范围 10–22）
  int code_font_size = 11;               // 代码字号（px，范围 10–16）
  int terminal_font_size = 13;           // 终端字号（px，范围 10–20）
  std::string text_font_family;          // 自定义正文字体列表（逗号分隔，空则默认）
  std::string code_font_family;          // 自定义代码字体列表（逗号分隔，空则默认）
  std::string terminal_font_family;      // 自定义终端字体列表（逗号分隔，空则默认）
  std::string busy_enter_behavior = "queue";  // "queue" 排队发送 | "steer" 插话发送
  std::string link_opening = "sidebar";       // "sidebar" 应用内侧边栏 | "new-tab" 默认浏览器
  bool show_usage_stats = true;          // 对话流显示 Token 与耗时胶囊
  bool action_cards_enabled = true;      // 个性化推荐卡片开关
  bool session_log_upload_enabled = false;  // 仅在用户明确开启时向官方 API 上传会话日志
  bool progress_updates_disabled = false;   // cordis.patch.yml 中 progress-updates 的 disabled 覆盖开关
  bool include_harness_identity = true;     // system-prompt.includeHarnessIdentity（实时读取）
  bool include_runtime_context = true;      // system-prompt.includeRuntimeContext（实时读取）
  std::optional<std::vector<std::string>> tool_order;  // system-prompt.toolOrder（实时读取；nullopt=字典序）
  bool tool_order_shape_invalid = false;    // 本次 toolOrder 非 null/字符串数组（保留上次有效顺序）
  bool agent_team_default_enabled = false;  // agent-team.defaultEnabled（新根会话 Team 默认值）
  bool tray_notice_shown = false;           // 首次最小化至托盘的系统通知是否已展示
  bool composer_preset_notice_dismissed = false;  // 未记录预设会话的底部模式切换引导气泡是否已关闭
  bool worktree_use_branch_prefix = false;        // Worktree 自动新建分支是否附加前缀
  std::string update_channel;               // 空串表示沿用构建默认渠道；显式值支持 "stable" | "develop" | "nightly"
  bool update_channel_unlocked = false;     // 是否已通过 5 连击确认解锁每日构建 (nightly) 渠道
  std::string update_mirror_url;            // 可选 HTTPS 下载镜像前缀（为空时直连 GitHub Releases）
  std::string update_config_error;          // 运行期瞬态字段（不落盘）：非空表示配置文件中的更新字段非法 ("channel" | "format")
  std::unordered_map<std::string, std::string> custom_shortcuts;  // commandId -> 快捷键串（空串表示移除）
  int max_agent_steps = 0;               // 单轮 Agent 最大步数（0 表示不设硬上限）
  int64_t auto_compact_tokens = 0;       // 自动压缩覆盖阈值（0 表示按模型可用窗口 80% 动态计算）
  int max_subagent_depth = 1;            // 子代理最大递归深度
  std::string graphics_backend = "default";
  float sidebar_width = 280.f;
  float dock_width = 0.f;                // 0 表示首次打开按当前视口宽度 45% 自动计算
  float chat_content_width = 0.f;        // 聊天正文列宽（0 表示随窗口自适应）
  bool dock_visible = false;
  bool show_code_work_view = true;
  std::string sidebar_group_by = "workspace";  // "workspace" | "workspace-tree" | "flat" | "plugin:<pid>:<mid>"
  std::string sidebar_order_by = "updated";    // "updated" | "manual"
  std::string sidebar_group_view = "tree";     // 外部侧栏分组展示："tree" | "drill"
  bool sidebar_group_nested = true;            // 外部侧栏分组桶内是否保留目录树嵌套
  std::unordered_map<std::string, std::string> sidebar_group_drill;     // mode_id -> 当前进入式分组 ID
  std::unordered_map<std::string, bool> sidebar_group_collapsed;        // "<mode_id>:<group_id>" -> 是否折叠
  std::unordered_map<std::string, bool> workspace_expanded;
  std::unordered_map<std::string, std::vector<std::string>> manual_session_orders;
  std::vector<std::string> unpinned_sidebar_panels;
  std::vector<std::string> pinned_sidebar_panels;
  std::vector<std::string> unread_session_ids;  // 手动/后台完成的会话未读标记持久化集
  std::string theme_preference = "system";  // "light" | "dark" | "system"（默认 system）
  std::string step_display_mode = "standard";  // "compact" | "standard" | "detailed" | "verbose"（桌面端默认 standard）
  std::string step_collapse_timing = "after_turn";  // "after_turn" | "next_input"
  std::string folded_replies = "all";  // "all" | "final_only"
  std::string default_provider = "deepseek-official";
  std::string default_model = "deepseek-flash";
  std::string default_reasoning_effort = "off";
  // 辅助模型自 cordis.patch.yml 的 auxiliary-model* 行读入，唯一事实源仍是共享 patch
  AuxiliaryModelSharedConfig auxiliary_model;
  std::unordered_map<std::string, AuxiliaryModelTaskConfig> auxiliary_tasks;
  // 压缩基础配置自 cordis.patch.yml 的 compaction-basic 行读入；任一非法键时整行不生效。
  CompactionBasicConfig compaction_basic;
  bool compaction_basic_valid = true;
  std::string compaction_basic_error;
  std::string default_permission_mode = "workspace-write";
  // 新任务默认 Agent 预设：优先用户选择（selectedDefault），其次部署默认，最终回退智能体模式
  std::string default_agent_preset = "ptc";
  std::optional<std::string> selected_agent_preset;  // agent-preset-registry.selectedDefault
  std::string deployment_agent_preset;   // agent-preset-registry.default / defaultPreset
  std::optional<bool> legacy_enabled;    // agent-preset-registry.legacyEnabled（nullopt 表示旧配置未声明）
  std::optional<bool> chat_enabled;      // ui-agent-preset.chatEnabled（nullopt 表示尚未选择）
  std::string deepseek_base_url;
  bool deepseek_models_overridden = false;
  std::vector<ModelDefinition> deepseek_models;
  RetryPolicyConfig deepseek_retry_policy;
  std::vector<ModelRouteProfile> custom_providers;
  std::vector<McpServerConfig> mcp_servers;
  std::vector<LspServerConfig> lsp_servers;
  std::unordered_map<std::string, PluginSavedState> plugins;
};

// ---- 配置解析诊断与来源（profile / home / --patch overlay 层叠） ----

enum class ConfigLayerKind : uint8_t { Profile, Home, Overlay };

struct ConfigLayerInfo {
  ConfigLayerKind kind = ConfigLayerKind::Profile;
  std::string label;  // "profile" | "home" | "overlay[i]"
  std::filesystem::path path;
};

// 一个生效配置键的来源（key 形如 "ui-theme.fontSize"、"llm-pi-ai.providers.k40.headers.X-Trace"）
struct ConfigSource {
  std::string layer;            // 层标签，同 ConfigLayerInfo::label
  ConfigLayerKind kind = ConfigLayerKind::Profile;
  std::filesystem::path file;
  int patch_index = -1;         // 该层内第几个顶层 patch（0 起）
  int line = 0;                 // 该 patch 起始行（1 起）
  std::string row_id;           // patch 目标行 id
  std::string key;              // 生效键路径（写入 sources 时填充）
};

// 无法等价应用、被拒绝或未识别的配置项诊断
struct ConfigDiagnostic {
  std::string code;             // 稳定诊断码，见 kConfigDiag* 常量
  std::string message;          // 人读说明
  std::string layer;            // 来自哪一层
  std::filesystem::path file;
  int line = 0;
  std::string path;             // 定位路径（行 id 或行 id + '.' + 配置键）
  std::string detail;           // !!js 原文等附加信息
};

inline constexpr std::string_view kConfigDiagUnsupportedJs = "UNSUPPORTED_JS_CONFIG";
inline constexpr std::string_view kConfigDiagUnsupportedSection = "UNSUPPORTED_CONFIG_SECTION";
inline constexpr std::string_view kConfigDiagUnsupportedField = "UNSUPPORTED_CONFIG_FIELD";
inline constexpr std::string_view kConfigDiagUnsupportedOption = "UNSUPPORTED_CONFIG_OPTION";
inline constexpr std::string_view kConfigDiagPlatformSkipped = "CONFIG_ROW_PLATFORM_SKIPPED";
inline constexpr std::string_view kConfigDiagInvalidValue = "CONFIG_VALUE_INVALID";
inline constexpr std::string_view kConfigDiagPatchInvalid = "CONFIG_PATCH_INVALID";
inline constexpr std::string_view kConfigDiagPatchNameMismatch = "CONFIG_PATCH_NAME_MISMATCH";
inline constexpr std::string_view kConfigDiagRetiredFeature = "RETIRED_FEATURE_CONFIG";

struct ConfigResolution {
  NativeUiConfig config;
  std::vector<ConfigLayerInfo> layers;
  std::vector<ConfigSource> sources;          // 逐键来源（后层覆盖后仅保留生效值来源）
  std::vector<ConfigDiagnostic> diagnostics;  // 未静默丢弃的配置项

  const ConfigSource* sourceOf(std::string_view key) const noexcept;
  bool hasDiagnostic(std::string_view code) const noexcept;
  bool hasDiagnostic(std::string_view code, std::string_view path) const noexcept;
};

// 单一事实来源配置存储：
// 1. 公共配置（模型提供商、DeepSeek 官方设置、通用/主题字体设置与共享插件）按下列顺序解析：
//    profiles/desktop/cordis.patch.yml -> $DSH_HOME/cordis.patch.yml -> 启动器 --patch overlay（argv 顺序）；
//    逐键保留最后写入来源，无法等价应用的 !!js / 未知段 / 嵌套块进入 ConfigResolution::diagnostics。
//    保存时仅原位回写 profiles/desktop/cordis.patch.yml 的脏段，保留未知段落与 !!js 表达式。
// 2. DSH-N 特有配置（快捷键、窗口/侧栏布局、LSP 与原生独有插件）：唯一持久化于 $DSH_HOME/dsh-native/config.json
class ConfigStore {
public:
  explicit ConfigStore(std::filesystem::path dsh_home, std::vector<std::filesystem::path> overlay_paths = {});

  // 启动器 --patch overlay 路径（argv 顺序，应用在 profile 与 home 层之上）；可在构造后设置
  void setOverlayPaths(std::vector<std::filesystem::path> overlay_paths);
  const std::vector<std::filesystem::path>& overlayPaths() const noexcept { return overlay_paths_; }

  const std::filesystem::path& nativeConfigPath() const noexcept { return native_config_path_; }
  const std::filesystem::path& homeCordisPatchPath() const noexcept { return home_cordis_patch_path_; }
  const std::filesystem::path& cordisPatchPath() const noexcept { return cordis_patch_path_; }

  // 解析完整配置层次并返回生效配置、逐键来源与诊断；load() 成功后会缓存同一份分辨率
  Result<ConfigResolution> resolve() const;
  Result<NativeUiConfig> load() const;
  // 最近一次 load()/resolve()/reloadSharedIfModified() 的来源与诊断快照（供设置界面/诊断命令展示）
  ConfigResolution lastResolution() const;
  // 辅助模型共享配置与各任务行的当前快照（小对象拷贝，供 LLM 调用发起时读取）
  AuxiliaryModelSettings auxiliarySettings() const;
  // 设置页快照：当前生效值 + 每行规范内容哈希 revision（默认值省略后等价的状态哈希相同）
  AuxiliaryRowsSnapshot auxiliaryRowsSnapshot() const;
  // 单行写入：锁内读盘 -> 校验 expected_revision -> 仅回写该行 -> 重读并返回新视图；
  // revision 失配返回 CONFLICT，其余读写失败不抛异常。
  Result<AuxiliaryWriteResult> mutateAuxiliaryRow(std::string_view ns,
                                                  const AuxiliaryRowEdit& edit,
                                                  std::string_view expected_revision) const;
  Result<void> save(const NativeUiConfig& cfg) const;
  // 仅原位更新 dsh-native/config.json 中的更新渠道与解锁标志（线程安全、不触碰其他字段或 cordis.patch.yml）
  Result<void> saveNativeUpdateFields(std::string_view channel, bool unlocked) const;

  // 层叠读取 $DSH_HOME/cordis.patch.yml 与 profiles/desktop/cordis.patch.yml 的自定义 MCP 快照与 revision
  Result<McpPatchSnapshot> loadMcpPatchSnapshot() const;

  // 唯一 MCP 写入入口：在 state_mu_ + 30s FileLock 内读盘 -> 校验 expected_revision（失配返 CONFLICT）->
  // 执行 mutator -> 层叠写回 profiles/desktop/cordis.patch.yml -> 刷新 shared_baseline_ 与双文件签名
  Result<McpPatchSnapshot> mutateMcpPatch(
      std::string_view expected_revision,
      std::function<Result<void>(std::vector<McpServerConfig>& rows)> mutator) const;

  // 轻量检测双层 cordis.patch.yml 外部变更（跟踪 home 与 desktop 双文件 mtime + size）：
  // 任一文件签名变化时重载公共配置段与 MCP 列表（保留全部 DSH-N 独有字段），返回是否发生重载
  Result<bool> reloadSharedIfModified(NativeUiConfig& cfg) const;

  void mergeCordisProfileDefaults(NativeUiConfig& cfg) const;

private:
  struct FileStamp {
    int64_t mtime_ms = 0;
    uint64_t file_size = 0;
    bool exists = false;
    bool operator==(const FileStamp&) const noexcept = default;
  };
  static FileStamp readFileStamp(const std::filesystem::path& path);

  std::filesystem::path dsh_home_;
  std::filesystem::path native_config_path_;
  std::filesystem::path home_cordis_patch_path_;
  std::filesystem::path cordis_patch_path_;
  std::filesystem::path desktop_package_json_path_;
  mutable std::mutex state_mu_;
  mutable bool has_shared_baseline_ = false;
  mutable FileStamp last_home_patch_stamp_;
  mutable FileStamp last_desktop_patch_stamp_;
  mutable NativeUiConfig shared_baseline_;
  std::vector<std::filesystem::path> overlay_paths_;
  mutable std::mutex resolution_mu_;
  mutable ConfigResolution last_resolution_;
};

}  // namespace dsh::compat
