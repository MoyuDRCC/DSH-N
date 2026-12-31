#pragma once

#include "agent/goal_state.h"
#include "agent/team_state.h"
#include "ui/model/trajectory_models.h"
#include "ui/model/model_i18n.h"

#include <nlohmann/json.hpp>

#include <cstdint>
#include <optional>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace dsh::ui {

// 按需解析紧凑 UTF-8 JSON 对象串（冷路径展开卡片时调用，避免常驻数千棵 nlohmann::json 红黑树）
inline nlohmann::json parseCompactJsonObject(std::string_view raw) {
  if (raw.empty() || raw.front() != '{') return nlohmann::json::object();
  try {
    auto j = nlohmann::json::parse(raw);
    if (j.is_object()) return j;
  } catch (...) {
  }
  return nlohmann::json::object();
}

// 类型安全的 JSON 字段读取（显式校验 is_object 与值类型，防止日志中 null/异型值触发 nlohmann::json::type_error）
inline std::string safeJsonStr(const nlohmann::json& obj, std::string_view key, std::string_view def = {}) {
  if (obj.is_object()) {
    if (auto it = obj.find(key); it != obj.end() && it->is_string()) return it->get<std::string>();
  }
  return std::string(def);
}

inline int64_t safeJsonInt(const nlohmann::json& obj, std::string_view key, int64_t def = 0) noexcept {
  if (obj.is_object()) {
    if (auto it = obj.find(key); it != obj.end() && it->is_number_integer()) return it->get<int64_t>();
  }
  return def;
}

inline bool safeJsonBool(const nlohmann::json& obj, std::string_view key, bool def = false) noexcept {
  if (obj.is_object()) {
    if (auto it = obj.find(key); it != obj.end() && it->is_boolean()) return it->get<bool>();
  }
  return def;
}

inline double safeJsonDouble(const nlohmann::json& obj, std::string_view key, double def = 0.0) noexcept {
  if (obj.is_object()) {
    if (auto it = obj.find(key); it != obj.end() && it->is_number()) return it->get<double>();
  }
  return def;
}

// FileMutationRow contentKilobytes：任一内容字段存在即对总 UTF-16 长度按 KB 向上取整。
inline size_t utf16CodeUnits(std::string_view s) noexcept {
  size_t units = 0;
  for (size_t i = 0; i < s.size();) {
    const unsigned char c = static_cast<unsigned char>(s[i]);
    size_t cp_len = 1;
    uint32_t cp = c;
    if ((c & 0xE0u) == 0xC0u && i + 1 < s.size()) {
      cp_len = 2;
      cp = ((c & 0x1Fu) << 6) | (static_cast<unsigned char>(s[i + 1]) & 0x3Fu);
    } else if ((c & 0xF0u) == 0xE0u && i + 2 < s.size()) {
      cp_len = 3;
      cp = ((c & 0x0Fu) << 12) | ((static_cast<unsigned char>(s[i + 1]) & 0x3Fu) << 6) |
           (static_cast<unsigned char>(s[i + 2]) & 0x3Fu);
    } else if ((c & 0xF8u) == 0xF0u && i + 3 < s.size()) {
      cp_len = 4;
      cp = ((c & 0x07u) << 18) | ((static_cast<unsigned char>(s[i + 1]) & 0x3Fu) << 12) |
           ((static_cast<unsigned char>(s[i + 2]) & 0x3Fu) << 6) |
           (static_cast<unsigned char>(s[i + 3]) & 0x3Fu);
    }
    units += cp > 0xFFFFu ? 2 : 1;
    i += cp_len;
  }
  return units;
}

inline std::wstring fileMutationSizeSuffix(const nlohmann::json& args) {
  if (!args.is_object()) return {};
  bool any = false;
  size_t units = 0;
  for (const char* key : {"content", "old_string", "new_string"}) {
    auto it = args.find(key);
    if (it != args.end() && it->is_string()) {
      any = true;
      units += utf16CodeUnits(it->get_ref<const std::string&>());
    }
  }
  if (!any) return {};
  return std::to_wstring((units + 1023) / 1024) + L"KB";
}

struct DeliverableFileItem {
  std::wstring path;
  std::wstring filename;
  std::wstring description;
};

struct TodoItemView {
  std::wstring content;
  std::wstring status;  // L"completed" | L"in_progress" | L"pending"
};

// 用户消息附件项（图片与通用文件卡片）
struct UserAttachmentItem {
  enum class Type : uint8_t { Image = 0, File = 1 };
  Type type = Type::Image;
  std::string attachment_id;
  std::wstring file_name;
  std::wstring media_type;
  int64_t bytes = 0;
  int image_width = 0;
  int image_height = 0;
};

// 轮末变更文件条目（供 TurnTail ChangedFiles 卡片与右侧 Diff 审查页签消费）
struct ChangedFileEntry {
  std::wstring rel_path;
  std::wstring moved_from;
  std::wstring language;
  int added = 0;
  int removed = 0;
  bool is_new = false;
  bool is_deleted = false;
  bool has_diff_baseline = false;
  std::string diff_before_utf8;
  std::string diff_after_utf8;
};

// 单轮按模型路由汇总的 Token 用量条目（供 TurnUsagePanel 气泡卡片展示）
struct TurnModelUsageItem {
  std::wstring provider;
  std::wstring model;
  int requests = 0;
  int64_t uncached_input = 0;
  int64_t cache_read = 0;
  int64_t cache_write = 0;
  int64_t output = 0;
  int64_t reasoning = 0;
};

struct TurnUsageBreakdown {
  int64_t total_tokens = 0;
  int64_t uncached_input = 0;
  int64_t cache_read = 0;
  int64_t cache_write = 0;
  int64_t output = 0;
  int64_t reasoning = 0;
  int cache_hit_percent = 0;
  int64_t duration_ms = 0;
  std::vector<TurnModelUsageItem> routes;
};

// apply_patch 多文件操作链接芯片
struct ToolPatchFileLink {
  std::wstring path;
  std::wstring moved_from;
  char op = 'M';  // 'A' 新增, 'M' 修改, 'D' 删除, 'R' 重命名
  int added = 0;
  int removed = 0;
  size_t first_line = 1;
};

// 工具展示变体分类（决定图标与卡片布局）
enum class ToolVariant : uint8_t {
  Generic = 0,
  Read,
  Search,
  Bash,
  Write,
  Edit,
  Patch,
  Code,
  Todo,
  Question,
  Image,
  Subagent,
  Web,
};

// 图片工具结果块里的持久附件引用（图片的事实来源）
struct ToolImageRef {
  std::string attachment_id;
  std::string media_type;
  std::string path;                 // 持久化后的完整路径；嵌套历史缺失时回退调用参数
  std::wstring extra_text;          // 图片信封外的追加文本
  int64_t bytes = 0;
  int width = 0;
  int height = 0;
  int original_width = 0;
  int original_height = 0;

  bool hasDimensions() const noexcept { return width > 0 && height > 0; }
  bool isValid() const noexcept {
    const bool media_ok = media_type == "image/png" || media_type == "image/jpeg" ||
                          media_type == "image/webp" || media_type == "image/gif";
    return !attachment_id.empty() && media_ok && bytes > 0 && hasDimensions() && !path.empty() &&
           ((original_width == 0 && original_height == 0) || (original_width > 0 && original_height > 0));
  }
};

// 递归嵌套子工具调用节点（PTC 或工作流子调用）
struct ToolSubCallView {
  std::string call_id;
  std::wstring name;
  std::wstring summary;
  std::wstring file_path;
  ToolVariant variant = ToolVariant::Generic;
  std::string args_utf8;
  std::string output_utf8;
  bool running = false;
  bool is_error = false;
  bool interrupted = false;
  std::string tool_meta_json;
  std::string image_attachment_id;
  std::vector<ToolImageRef> tool_images;
  bool image_card_valid = false;
  std::string card_type;
  std::wstring summary_suffix;              // 文件改写大小后缀
  std::vector<ToolPatchFileLink> patch_files;  // apply_patch 子调用目标文件
  bool file_link = false;                   // 参数路径是否为可点击打开的绝对工作区路径
  bool background = false;                  // 主动后台启动的 Shell 子调用（args.run_in_background 或 meta.background）

  bool hasToolMeta() const noexcept { return !tool_meta_json.empty(); }
  nlohmann::json parseToolMeta() const { return parseCompactJsonObject(tool_meta_json); }
};

// AskQuestion 历史交互问答卡片数据
struct AskQuestionOptionView {
  std::wstring label;
  std::wstring description;
  bool selected = false;
};

struct AskQuestionEntryView {
  std::wstring header;
  std::wstring question;
  bool multi_select = false;
  std::vector<AskQuestionOptionView> options;
  std::wstring custom_answer;
};

// 子代理派生记录（用于父会话工具卡片跳转与顶栏同级切换）
struct SubagentSpawnRecord {
  std::string child_session_id;
  std::string call_id;
  int turn = 0;
  std::wstring name;
  std::wstring agent_type;
  std::wstring role_title;
  std::wstring prompt_preview;
  std::wstring result_summary;
  int64_t duration_ms = 0;         // 子会话 timing 的累计已结束耗时
  int64_t total_tokens = 0;
  int64_t started_at_ms = 0;       // catalog 创建时间（也作为无 activeSince 时的起点）
  int64_t ended_at_ms = 0;         // 最近一轮结束时间（来自子会话 turn/end）
  int64_t active_since_ms = 0;     // 子会话当前打开回合的 turn/start
  std::string parent_session_id;   // 父会话 id
  std::string mode;                // catalog/descriptor：continuable / one-shot / external
  int depth = 0;
  bool external = false;
  bool running = false;
  bool failed = false;
  bool last_turn_completed = false; // 无失败正常结束才显示 Done；其余非运行态保持 Inactive
};

// 子代理血缘中可点击的祖先面包屑
struct SubagentLineageCrumb {
  std::string session_id;
  std::wstring title;
};

// 当前会话的子代理血缘面包屑视图
struct SubagentLineageView {
  bool is_subagent = false;
  std::string parent_session_id;
  std::wstring parent_title;
  std::wstring self_role;
  std::wstring self_agent_type;
  bool self_running = false;
  std::string mode = "unknown";  // descriptor mode：continuable / one-shot / unknown / external
  bool continuable = false;
  std::vector<SubagentLineageCrumb> ancestors;  // 从根到祖父（不含直接父；直接父沿用 parent_title）
  std::vector<SubagentSpawnRecord> siblings;
  std::vector<SubagentSpawnRecord> children;    // 当前子代理自己的直接子目录
};

// 单条展示节点模型（涵盖全部节点形态与两级过程折叠）
struct ChatDisplayItem {
  uint64_t stable_id = 0;
  uint64_t revision = 1;
  uint64_t seq = 0;
  uint64_t end_seq = 0;                 // 轮末截断位点（供 forkSessionAtSeq 精确按轮分叉）
  uint64_t parent_turn_process_id = 0;  // >0 表示受外层 TurnProcess 一级折叠控制
  uint64_t parent_group_id = 0;         // >0 表示归属内层 ProcessGroup 二级折叠容器
  int turn = 0;
  int step = 0;

  enum class Kind : uint8_t {
    User = 0,
    Steering,
    TurnTrigger,
    Compaction,
    Command,
    TurnProcess,
    ProcessGroup,
    ContextInjection,
    SystemPrompt,
    Reasoning,
    ToolCall,
    ModelRetry,
    TurnError,
    TurnMaxTokens,
    Assistant,
    TurnTail,
    Divider,
  };
  Kind kind = Kind::User;

  std::wstring title;
  std::wstring body;
  std::wstring quoted_text;
  std::wstring timestamp_label;
  std::string trigger_stop_reason;       // TurnTrigger：子代理结算事件的 stopReason
  std::string trigger_sender_session_id; // TurnTrigger：来源子代理/发送者 Session id

  // 用户/引导消息多模态附件与引用胶囊
  std::vector<UserAttachmentItem> attachments;
  std::vector<std::wstring> reference_labels;
  std::vector<std::wstring> skill_names;

  // 压缩检查点元数据（点击在右侧 Dock 预览完整摘要）
  bool manual_compaction = false;
  int shadowed_event_count = 0;
  int64_t shadowed_tokens = 0;
  std::string compaction_summary_utf8;

  // 过程折叠容器元数据（TurnProcess / ProcessGroup 策略状态机）
  int64_t duration_ms = 0;
  bool bounded_scroll_when_expanded = false;
  bool turn_foldable = true;            // TurnProcess 是否允许手动折叠（verbose / 失败 / 中止 / 插话 / 无过程内容为 false）
  bool group_header_hidden = false;     // ProcessGroup 平铺模式隐藏分组头（verbose / detailed 运行态或延后收起态）
  bool group_live = false;              // ProcessGroup 处于进行中状态（驱动标题流光与实时详情）
  uint8_t group_icon_cat = 0;           // 主导活动分类索引（ProcessActivityCategory）
  uint8_t group_closed_icon_cat = 0;    // 闭合态主导活动分类（流式回复出现时即时切换）
  std::wstring group_closed_title;      // 闭合态汇总标题（流式回复出现时即时切换）
  std::wstring group_live_detail;       // standard 模式下运行中分组头附带的实时细节（最多 160 字符）

  // 上下文注入 / 系统提示词更新 / 动态工具增删结构化载荷（紧凑 JSON 串，展开态按需解析）
  std::string context_source_json;
  std::wstring context_notice_summary;  // notice 表单热摘要（折叠态零解析）
  std::string context_form;
  std::string context_role;  // "context" | "recall" | "tool-update"
  std::vector<std::wstring> tool_additions;
  std::vector<std::wstring> tool_removals;
  bool steering_batch_start = false;  // 本次 claim 批次首条插话（上方预留 44+delta 尾槽）

  // 富工具调用载荷（大文本以 UTF-8 存储，展开态按需转换渲染）
  ToolVariant tool_variant = ToolVariant::Generic;
  std::string call_id;
  std::string subagent_session_id;
  std::string image_attachment_id;
  std::vector<ToolImageRef> tool_images;
  bool image_card_valid = false;
  std::wstring tool_name;
  std::wstring tool_summary;
  std::wstring tool_summary_suffix;   // 不截断后缀（如 "+3 / ✓2"、"4KB"）
  std::wstring tool_error_summary;    // 失败且无退出码时的首行错误摘要
  std::wstring tool_error_name;       // tool/result.error.name
  std::wstring tool_error_code;       // tool/result.error.code（Auto 未执行判断的单一真源）
  std::wstring tool_error_reason;     // tool/result.error.reason 原始未执行/失败理由（不翻译）
  std::wstring tool_file_path;
  size_t tool_line_start = 0;
  size_t tool_line_end = 0;
  int exit_code = 0;
  bool has_exit_code = false;
  std::wstring exit_signal;           // 如 "SIGTERM"
  bool null_exit_code = false;
  bool run_in_background = false;
  bool tool_args_complete = true;       // tool_args_utf8 仅为预览；截断后不得再解析它判定 Shell 参数
  bool shell_description_omitted = false;  // populate 按完整 Shell 参数得出的 description 省略事实（供截断预览结算）
  bool shell_started_terminal = false;     // populate 用完整参数得到的不可变初始终端事实（跨多次结果 attach 保持）
  std::string tool_args_utf8;
  std::string tool_output_utf8;
  std::string diff_before_utf8;
  std::string diff_after_utf8;
  std::wstring diff_lang;
  int diff_added = 0;
  int diff_removed = 0;
  std::vector<ToolPatchFileLink> patch_files;
  std::vector<TodoItemView> tool_todos;
  std::vector<AskQuestionEntryView> questions;
  std::vector<ToolSubCallView> sub_calls;
  // 工具卡片热路径标量 + 冷态紧凑 UTF-8 JSON 载荷（避免数千个折叠工具常驻 nlohmann::json DOM）
  std::string tool_card_type;
  std::wstring tool_description;
  std::wstring tool_web_url;  // Web 类工具完整 URL（折叠态热路径零 JSON 解析）
  bool tool_has_plan_review = false;
  int tool_total_lines = 0;
  std::string tool_meta_json;

  bool isPlanReviewCard() const noexcept { return kind == Kind::ToolCall && tool_has_plan_review; }
  bool isPtcCard() const noexcept { return tool_variant == ToolVariant::Code || tool_card_type == "ptc"; }
  bool hasImageCard() const noexcept {
    if (tool_variant != ToolVariant::Image || is_error || tool_name != L"read_image" ||
        tool_file_path.find_first_not_of(L" \t\r\n") == std::wstring::npos ||
        !image_card_valid || tool_images.empty()) return false;
    for (const auto& image : tool_images) {
      if (!image.isValid()) return false;
    }
    return true;
  }
  bool hasToolMeta() const noexcept { return !tool_meta_json.empty(); }
  nlohmann::json parseToolMeta() const { return parseCompactJsonObject(tool_meta_json); }
  void setToolMeta(const nlohmann::json& meta) {
    if (!meta.is_object() || meta.empty()) {
      tool_card_type.clear();
      tool_has_plan_review = false;
      tool_total_lines = 0;
      tool_meta_json.clear();
      return;
    }
    tool_card_type = (meta.contains("cardType") && meta["cardType"].is_string())
                         ? meta["cardType"].get<std::string>()
                         : std::string{};
    tool_has_plan_review =
        (tool_card_type == "plan_review") ||
        (meta.contains("planReview") && meta["planReview"].is_object());
    tool_total_lines = 0;
    if (auto it = meta.find("totalLines"); it != meta.end() && it->is_number_integer()) {
      tool_total_lines = it->get<int>();
    } else if (auto it2 = meta.find("total_lines"); it2 != meta.end() && it2->is_number_integer()) {
      tool_total_lines = it2->get<int>();
    }
    tool_meta_json = meta.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
  }
  bool hasContextSource() const noexcept { return !context_source_json.empty(); }
  nlohmann::json parseContextSource() const { return parseCompactJsonObject(context_source_json); }
  void setContextSource(const nlohmann::json& src) {
    if (!src.is_object() || src.empty()) {
      context_source_json.clear();
      return;
    }
    context_source_json = src.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
  }

  // 模型重试与轮次错误元数据
  enum class RetryState : uint8_t { Scheduled = 0, Started, Cancelled, Completed, Failed };
  RetryState retry_state = RetryState::Scheduled;
  bool retry_infinite = false;
  int64_t retry_event_ms = 0;         // llm/retry 落盘时间戳，防止虚拟列表回收重置倒计时
  int retry_attempt = 0;
  int retry_max = 0;
  int64_t retry_delay_ms = 0;
  std::wstring error_code;
  std::wstring error_message;  // 原始失败诊断（不翻译；视图按失败码规则决定是否展示）

  // 轮末操作栏与交付物汇总（归属 TurnTail）
  int64_t turn_tokens = 0;
  TurnUsageBreakdown usage_breakdown;
  std::vector<ChangedFileEntry> changed_files;
  std::vector<DeliverableFileItem> deliverables;
  std::vector<nlohmann::json> created_schedules;
  std::string assistant_msg_id;
  int feedback = 0;  // 0 无，1 点赞，-1 点踩
  bool has_asst_reply = false;
  bool can_fork_turn = false;
  bool ends_with_response = false;

  bool tool_done = true;
  bool is_error = false;
  bool interrupted = false;
  bool collapsed = true;
  bool is_final_turn = false;
};

// TurnRailItem / TurnNavigationItem：单轮次导航刻度、悬停预览与精确锚点
struct TurnNavItem {
  int turn = 0;
  std::wstring prompt;
  std::wstring response;
  size_t anchor_item_index = 0;
  bool loaded = true;
  bool running = false;
};

// sessionStats + tokenUsage 投影聚合数据
struct SessionStatsSummary {
  int turns = 0;
  int steps = 0;
  int64_t llm_ms = 0;
  int64_t tool_ms = 0;
  int64_t ttft_ms = 0;
  int ttft_steps = 0;
  int64_t decode_ms = 0;
  int64_t decode_tokens = 0;
  int64_t uncached_input_tokens = 0;
  int64_t cache_read_tokens = 0;
  int64_t cache_write_tokens = 0;
  int64_t output_tokens = 0;
};

struct ContextBreakdownView {
  int64_t system_tokens = 0;
  int64_t tools_tokens = 0;
  int64_t message_tokens = 0;
};

// 压缩条跨轮遮蔽汇总基线（供历史翻页切片复现旧格式压缩检查点的遮蔽条数与 Token）
struct CompactionShadowSeed {
  int shadowed_count = 0;
  int64_t shadowed_tokens = 0;
  bool manual = false;
};

struct ProjectedSessionView {
  std::wstring title;
  std::vector<ChatDisplayItem> items;
  std::vector<TurnNavItem> turn_nav_items;
  std::vector<TodoItemView> todos;
  std::vector<TrajectoryRow> trajectory_rows;
  std::vector<SubagentSpawnRecord> spawned_subagents;
  agent::TeamProjection agent_team;
  std::optional<agent::GoalRecord> active_goal;
  int turn_count = 0;
  int step_count = 0;
  int unloaded_turn_count = 0;  // 历史滑动窗口省略未物化的较早轮次数
  int loaded_from_turn = 1;     // 当前已物化的最早轮次号
  int64_t total_session_tokens = 0;
  int cache_hit_percent = 0;
  int64_t session_duration_ms = 0;
  int64_t active_turn_start_ms = 0;     // 当前未闭合运行中轮次的 turn/start 时间戳（供 RunningStatus 持久锚定计时）
  std::string environment_id;           // workspace-root/change 可选非本地执行环境 ID
  std::string environment_cwd;          // workspace-root/change 可选非本地执行环境目录
  std::string followed_environment_id;  // environment/change 最新记录的已保存环境 ID（空表示从未记录）
  std::string permission_preset;        // permission/preset 或 sandbox/mode 投影出的会话级生效权限预设
  std::string recorded_preset;          // 会话头或 agent-preset/selected 记录的生效预设 ID
  bool preset_selectable = true;        // 未记录预设且未进入首轮（无 turn/start）时允许选择预设
  bool has_turn_start = false;          // 会话是否出现过 turn/start（粘性）
  bool has_request_header = false;      // 会话是否出现过 request/header（粘性）
  std::string active_provider;          // 会话级生效模型提供方（model/selection 或 request/header 投影）
  std::string active_model;             // 会话级生效模型 ID（model/selection 或 request/header 投影）
  std::string active_reasoning_effort;  // 会话级生效思考强度（model/selection 或 request/header 投影）
  bool plan_mode = false;               // plan/mode 投影出的会话级 Plan 模式状态
  std::vector<std::string> side_conversation_ids;  // 来自 ignorable plugin:client-ui-sidechat/forked 的侧边子会话列表
  int64_t estimated_context_tokens = 0;
  int64_t reported_context_window = 0;
  SessionStatsSummary stats;
  ContextBreakdownView context_breakdown;
  std::vector<std::pair<std::string, nlohmann::json>> plugin_records;
  // 跨轮基线上下文（供区间精准解码与增量前插复用，保证折叠策略、点赞态与旧格式压缩统计与全量投影一致）
  int max_human_turn = 0;
  uint64_t continuable_error_seq = 0;  // 末轮因可续跑瞬态错误结束时的 turn/end seq
  std::unordered_map<std::string, int> feedback_by_msg_id;
  std::unordered_map<std::string, CompactionShadowSeed> compaction_shadows;
};

// 判断错误码是否属于允许手动原地续跑的 7 个瞬态失败码
bool isContinuableFailureCode(std::string_view code) noexcept;

// 统一处理 AUTH 脱敏与常见失败码本地化文案
std::wstring formatFailureMessage(std::string_view code,
                                    std::string_view raw_message,
                                    bool english,
                                    const TrFn& tr = {},
                                    std::string_view language = {});

}  // namespace dsh::ui
