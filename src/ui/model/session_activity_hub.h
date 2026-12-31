#pragma once

#include "plugin/services/cua_service.h"
#include "plugin/services/forge_service.h"
#include "ui/model/chat_models.h"
#include "ui/model/view_types.h"

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace dsh::ui {

// 会话活动项七态；Stopping 只是 Running 的展示文案，不是状态
enum class SessionActivityStatus : uint8_t {
  Attention = 0,
  Running = 1,
  Waiting = 2,
  Done = 3,
  Failed = 4,
  Canceled = 5,
  Inactive = 6,
};

// 会话岛只统计 running 与 attention；waiting 仍属于活跃组但不计入岛
inline bool isActivityIslandCounted(SessionActivityStatus st) noexcept {
  return st == SessionActivityStatus::Running || st == SessionActivityStatus::Attention;
}

// 统一活动排序的活跃组：attention / running / waiting
inline bool isActivityActiveGroup(SessionActivityStatus st) noexcept {
  return st == SessionActivityStatus::Attention || st == SessionActivityStatus::Running ||
         st == SessionActivityStatus::Waiting;
}

// 仍在执行/可被停止的状态（Stopping 归入 Running）
inline bool isActivityInProgress(SessionActivityStatus st) noexcept {
  return st == SessionActivityStatus::Running;
}

// 活动时间：数值时间用于排序、运行时长或相对时间；固定标签原样显示，不用 0 兼作“无”。
enum class ActivityTimeKind : uint8_t { None, Timestamp, Label };
struct ActivityTime {
  ActivityTimeKind kind = ActivityTimeKind::None;
  int64_t at_ms = 0;
  std::wstring label;
};

struct SessionEnvironmentFolder {
  std::string path;
  bool available = true;
  bool main = false;
};

struct SessionPanelRow {
  std::string id;
  std::string target_id;        // 如子会话 id / job id / 文件路径
  std::wstring title;
  std::wstring hover_title;     // 悬停标题覆盖：后台任务无 description 时显示本地化任务类型名
  std::wstring command;         // 后台任务完整命令（悬停等宽预览、展开面板复制）
  std::wstring hover_detail;    // 悬停首行补充说明（子智能体：名称行）
  std::wstring detail;          // 悬停详情补充行（不再画成行内第二行）
  std::wstring extra_detail;    // 展开态/详情附加说明
  std::wstring status_text;     // 数据源覆盖的状态与时间文案（CUA: 操作中 / 空闲 / 已结束）
  ActivityTime time;            // 唯一时间来源：不把 started/finished/lastUsed 混用
  std::string icon_png_path;    // 可选原生 PNG 图标路径，提供时覆盖状态图标
  SessionActivityStatus status = SessionActivityStatus::Inactive;
  bool clickable = false;
  bool blocked = false;
  bool may_stop = false;        // 只有实际 Running 且有停止权限的任务才为 true
  bool has_output = false;      // jobs 有可展开输出
  bool expandable = false;      // 分栏内容可展开（共享任务 failure 合成行不可展开）
  bool external = false;        // 外部子智能体：静态叶子，不提供打开/侧边栏动作
  std::string workspace_id;     // environment 行关联工作区（编辑按钮）
  bool may_edit_workspace = false;
  bool environment_folder = false;      // environment 分栏的主目录/额外目录行
  bool environment_main = false;        // 主目录行（其余目录为其子行）
  bool environment_unavailable = false; // 资源检查判定不可用
  int environment_extra_count = 0;      // 主目录行：额外目录数量（+N）
  int environment_extra_unavailable = 0; // 主目录行：额外目录中不可用数量
  int exit_code = 0;            // 后台任务退出码（状态行/展开面板展示）
  int64_t duration_ms = 0;      // 有已计算耗时但无绝对起点的来源（如子智能体）
  int64_t total_tokens = 0;
  bool has_duration = false;    // 是否有已计算耗时（允许值为 0）
  bool has_tokens = false;      // 是否有用量数据（允许值为 0）
  double fold_weight = 1.0;     // 权重缺省 1；已结束 jobs 为 0
};

// 会话面板中的一张 PR/MR 卡片：有完整快照时显示 checks/review/merge；仅列表摘要时显示读取中/失败。
struct SessionChangeRequestCard {
  std::string key;              // ForgeService 快照键：工作区路径或 "url:<url>"
  std::string url;
  std::string title;
  std::string host;
  std::string forge_kind;       // github | gitlab
  std::string head_branch;
  std::string base_branch;
  std::string state;            // OPEN | MERGED | CLOSED
  std::string merge_state;
  std::string review_decision;
  std::string head_sha;
  std::string checks_rollup;
  std::string load_error;
  int number = 0;
  int additions = 0;
  int deletions = 0;
  int unresolved_threads = 0;
  bool draft = false;
  bool has_snapshot = false;
  bool loading = false;
  bool auto_merge_enabled = false;
  bool action_busy = false;
  std::string last_action_error;
  std::vector<plugin::ForgeCheckItem> checks;
};

// 仓库宿主需要登录或无法检查时，显示在卡片上方的状态行。
struct SessionForgeSignIn {
  std::string host;
  std::string forge;
  std::string command;
  std::string message;
  bool tool_missing = false;
};

struct SessionPanelSection {
  std::string id;               // environment | change-requests | subagents | sidechat | shared-tasks | background-jobs | computer-use-apps
  int order = 0;
  std::wstring label;
  std::wstring count_summary;   // 旧字段保留空；标题统一展示总项数
  std::vector<SessionPanelRow> rows;
  int active_count = 0;
  bool uncounted = false;
  bool activity = true;         // false = 环境/变更请求等静态分栏，不参与活动预算
  std::vector<SessionChangeRequestCard> change_requests;  // change-requests 分栏的完整卡片流
  bool has_forge_signin = false;
  SessionForgeSignIn forge_signin;
};

struct SessionIslandPart {
  std::string section_id;
  std::wstring title;
  int active_count = 0;
  bool uncounted = false;
};

struct SessionPanelSnapshot {
  std::vector<SessionPanelSection> sections;
  std::vector<SessionIslandPart> island_parts;
  int total_active = 0;
};

enum class SessionJobState : uint8_t { Running, Stopping, Completed, Failed, Canceled };

struct SessionJobSummary {
  std::string id;
  std::string session_id;          // 作业所属会话；停止权限按该会话所有权判定
  std::wstring command;
  std::string description;         // 上游 job.description：非空时作为行标题/悬停标题
  std::string kind;                // 任务类型（bash/pwsh/ssh/terminal/subagent），用于兜底悬停标题
  std::string progress;            // 上游 JobView.progress：实时进度行（运行中）
  std::string detail;              // 上游 JobView.detail：终态原因（结算后）
  SessionJobState state = SessionJobState::Running;
  int exit_code = 0;
  int64_t started_at_ms = 0;
  int64_t finished_at_ms = 0;
  std::wstring output_preview;
  bool has_output = false;
  bool may_stop = false;           // 由 composer 按 session ownership + JobLifecycle 显式计算
};

struct SessionActivityInputs {
  bool english = false;
  // 控制器注入的 tr(zh,en) 六语种解析；未注入时按 english 回退到中/英（模型层测试可省略）
  std::function<std::wstring(const wchar_t*, const wchar_t*)> tr;
  std::string session_id;
  std::string workspace_utf8;
  std::string workspace_id;
  std::wstring workspace_name;
  std::string environment_id;
  std::string environment_cwd;
  // 环境目录（主目录在首，后接工作区环境的其余目录），含资源检查结果；为空时回退 environment_cwd。
  const std::vector<SessionEnvironmentFolder>* environment_dirs = nullptr;
  std::string forge_branch;
  std::string forge_pr_title;
  int forge_pr_number = 0;
  std::string forge_checks_rollup;
  const std::vector<plugin::ForgePrSummaryItem>* forge_change_requests = nullptr;
  const std::vector<SessionChangeRequestCard>* change_requests = nullptr;
  const SessionForgeSignIn* forge_signin = nullptr;
  const std::vector<SubagentSpawnRecord>* subagents = nullptr;
  const std::vector<SessionListRow>* all_sessions = nullptr;
  bool sidechat_enabled = false;
  const agent::TeamProjection* team = nullptr;
  const std::vector<SessionJobSummary>* jobs = nullptr;
  const std::vector<plugin::CuaSessionAppRow>* cua_apps = nullptr;
};

SessionPanelSnapshot buildSessionPanelSnapshot(const SessionActivityInputs& in);
std::wstring abbreviateHomePathWide(std::string_view path_utf8);

}  // namespace dsh::ui
