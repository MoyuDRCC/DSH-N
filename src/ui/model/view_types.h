#pragma once

#include "agent/interaction.h"
#include "ui/model/chat_models.h"

#include <cstdint>
#include <filesystem>
#include <functional>
#include <string>
#include <vector>

namespace dsh::ui {

enum class MainPage : uint8_t { Chat = 0, Plugins = 1, Schedules = 2, PluginPage = 3 };

enum class ConversationTab : uint8_t { Chat = 0, Trajectory = 1, Statistics = 2 };

enum class SettingsSection : uint8_t {
  Account = 0,
  General = 1,
  Models = 2,
  Presets = 3,
  Ssh = 4,
  PluginSettings = 5,
};

enum class SessionFilterMode : uint8_t { Active = 0, All = 1, Archived = 2 };
enum class SessionGroupMode : uint8_t { ByWorkspace = 0, WorkspaceTree = 1, Flat = 2 };
enum class SessionOrderMode : uint8_t { Updated = 0, Manual = 1 };

enum class SidebarModalKind : uint8_t {
  None = 0,
  EditWorkspace = 1,
  DeleteWorkspace = 2,
  ConfirmStopArchive = 3,
  ConfirmDeleteSession = 4,
  ConfirmInstallationDirectory = 5,
};

struct SidebarDirectoryEntry {
  std::string path;
  bool available = true;
};

enum class ToastTone : uint8_t { Neutral = 0, Success = 1, Warning = 2 };

struct SidebarToastNotice {
  uint64_t id = 0;
  std::wstring message;
  int64_t expires_ms = 0;
  ToastTone tone = ToastTone::Neutral;
  std::string undo_archive_session_id;
  bool show_filter_archived = false;
  std::wstring action_label;
  std::string action_plugin_id;
  std::string action_id;
  nlohmann::json action_payload = nlohmann::json::object();
  std::function<void()> action_callback;
};

struct SidebarActionModal {
  SidebarModalKind kind = SidebarModalKind::None;
  std::string target_id;      // workspace_id 或 session_id
  std::string target_key;     // workspace 归一化路径键
  std::string target_path;    // 待确认的安装目录内路径
  std::wstring current_name;  // 当前标题/名称
  std::wstring detail;        // 辅助说明或完整路径
  std::string environment_id;
  bool folders_editable = false;
  std::vector<SidebarDirectoryEntry> directories;
  bool has_running = false;
  std::vector<std::wstring> active_schedule_titles;
};

struct FileTreeRow {
  std::wstring rel_path;
  std::wstring name;
  int depth = 0;
  bool is_dir = false;
  bool expanded = false;
};

struct SessionListRow {
  std::string id;
  std::wstring title;
  std::string cwd;
  std::string agent_preset = "standard";
  std::string origin;             // "subagent" / "side" 从属子会话在主工作区列表中过滤隐藏
  std::string parent_session_id;  // 父会话 ID（分叉或子代理血缘追溯）
  std::wstring workspace_label;
  std::wstring search_snippet;    // 全文检索命中摘要行
  int search_rank = -1;           // provider 返回的会话命中序（越小越靠前）
  std::vector<std::pair<size_t, size_t>> search_highlights;  // search_snippet 内的 UTF-16 half-open 高亮区间
  std::filesystem::path log_path;
  int version = 4;
  int64_t modified_ms = 0;
  int64_t created_ms = 0;
  uint64_t file_bytes = 0;
  bool pinned = false;
  bool archived = false;
  bool blank = false;               // 尚无 turn/start 的空白会话，仅当前选中时在侧边栏可见
  bool is_seeded = false;
  bool title_hydrated = true;
  bool unread = false;              // 后台完成但用户尚未点开的未读标记
  bool failed = false;              // 最近一轮执行失败
  bool running_bg = false;          // 后台轮次运行中
  int running_subagents = 0;        // 运行中子代理数
  std::string pending_interaction;  // "" | "approval" | "plan" | "question"
  bool has_schedule = false;        // 关联有未结束定时任务
};

struct WorkspaceGroup {
  std::string key;
  std::string workspace_id;         // 关联 WorkspaceRecord::id（未注册工作区为空）
  std::string parent_key;           // 工作区树模式下的父工作区键
  int depth = 0;                    // 工作区树层级深度
  int64_t created_ms = 0;           // 创建时间戳（毫秒）
  std::wstring name;
  std::string path;
  bool expanded = false;
  bool has_unarchived_sessions = false;  // 该工作区下是否存在未归档的非空白主会话（跨筛选模式预计算）
  std::vector<size_t> session_indices;
};

struct PendingApproval {
  std::string session_id;
  std::string call_id;
  std::wstring tool_name;
  std::wstring arguments;
  bool is_mutating = false;
  uint64_t req_seq = 0;
};

struct PendingUserQuestion {
  std::string session_id;
  std::string call_id;
  std::vector<agent::UserQuestionItem> questions;
  uint64_t req_seq = 0;
  int64_t deadline_steady_ms = 0;  // >0 表示存在进行中的阻塞超时截止点（steady_clock 毫秒时间戳）
  bool deadline_held = false;      // 用户与卡片发生指针/焦点/按键交互后永久取消本次超时

  bool isPlanReview() const noexcept {
    return !questions.empty() && questions[0].intent_kind == "plan-review";
  }

  bool isCuaFirstUse() const noexcept {
    return call_id.empty() && questions.size() == 1 &&
           agent::isCuaFirstUseQuestionItem(questions[0]);
  }

  bool isCuaApproval() const noexcept {
    return questions.size() == 1 &&
           (questions[0].intent_kind == "cua-app-approval" ||
            questions[0].intent_kind == "cua-system-input");
  }
};

struct CompactionPreviewTab {
  std::wstring tab_key;
  std::wstring title;
  std::wstring summary_markdown;
  int shadowed_event_count = 0;
  int64_t shadowed_tokens = 0;
  bool manual = false;
};

struct TurnDiffReviewTab {
  std::wstring tab_key;
  int turn = 0;
  size_t selected_file_idx = 0;
  bool side_by_side = true;
  bool word_wrap = false;
  std::vector<ChangedFileEntry> files;
};

struct McpLiveStatus {
  bool testing = false;
  bool connected = false;
  int64_t latency_ms = 0;
  std::wstring error;
  std::vector<std::wstring> tools;
};

struct SshConnectionTestUiState {
  bool testing = false;
  bool ok = false;
  int64_t handshake_ms = 0;
  std::wstring endpoint;
  std::wstring fingerprint;
  std::wstring remote_uname;
  std::wstring remote_home;
  std::wstring error;
};

struct SshRemoteDirEntryView {
  std::wstring name;
  std::wstring full_path;
  bool is_dir = false;
  uint64_t size_bytes = 0;
};

struct SshActiveConnectionUiView {
  std::string host_id;
  std::wstring endpoint;
  std::wstring fingerprint;
  bool healthy = false;
  size_t active_execs = 0;
  size_t active_ptys = 0;
  size_t active_forwards = 0;
};

struct SshKnownHostKeyUiView {
  std::wstring host_pattern;
  std::wstring algorithm;
  std::wstring fingerprint;
};

struct SshPortForwardUiView {
  std::string id;
  std::string host_id;
  std::wstring local_addr;   // 如 "127.0.0.1:15432"
  std::wstring remote_addr;  // 如 "127.0.0.1:5432"
  size_t active_connections = 0;
};

struct ScheduledDeliveryView {
  std::wstring scheduled_at;
  std::wstring delivered_at;
  std::string message_id;
  std::string target_session_id;
  std::wstring prompt;
};

struct ScheduledItemView {
  std::string id;
  std::string session_id;
  std::wstring title;
  std::wstring prompt;
  int interval_sec = 0;
  int runs_done = 0;
  int64_t next_run_ms = 0;
  bool recurring = false;
  bool paused = false;
  bool finished = false;
  std::string rule_kind;
  std::string target_kind;
  std::string target_cwd;
  std::string target_preset;
  std::string target_destination_kind;
  std::string target_workspace_id;
  std::wstring time_zone;
  std::wstring rule_detail;
  std::string local_time;
  std::vector<int> weekdays;
  std::string cron_expression;
  std::string rrule_text;
  int64_t after_seconds = 0;
  int64_t every_seconds = 0;
  std::string created_at_iso;
  std::string updated_at_iso;
  bool execution_active = false;
  int64_t delivery_floor_ends_at_ms = 0;
  bool earlier_records_unavailable = false;
  bool earlier_records_pruned = false;
  int retention_days = 30;
  int retention_records = 200;
  std::wstring status;
  std::vector<ScheduledDeliveryView> delivery_history;
};

struct TurnStatsView {
  int64_t input_tokens = 0;
  int64_t output_tokens = 0;
  int64_t elapsed_ms = 0;
  int tool_calls = 0;
};

struct ContextMeterView {
  int64_t estimated_tokens = 0;
  int64_t context_window = 128000;
  int percent = 0;
  ContextBreakdownView breakdown;
};

struct ModelChoiceItem {
  std::string provider_id;
  std::string model_id;
  std::wstring display_name;
  std::wstring badge_text;
  std::string badge_tone;  // "neutral" | "info" | "success" | "warning"
};

struct ModelProviderGroupView {
  std::string provider_id;
  std::wstring provider_name;
  std::vector<ModelChoiceItem> models;
};

struct SlashCommandUiItem {
  std::wstring name;
  std::wstring label;
  std::wstring description;
  std::wstring section;
  std::wstring icon;
  bool is_skill = false;
  bool leading_only = false;
};

enum class ComposerCommandPopup : uint8_t {
  None = 0,
  Model,
  Permission,
};

}  // namespace dsh::ui
