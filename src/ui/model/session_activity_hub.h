#pragma once

#include "plugin/services/cua_service.h"
#include "ui/model/chat_models.h"
#include "ui/model/view_types.h"

#include <string>
#include <vector>

namespace dsh::ui {

// 严格对齐原版 sessionActivities 状态枚举；会话岛仅统计 Running 与 Stopping
enum class SessionActivityStatus : uint8_t {
  Queued = 0,
  Running = 1,
  Stopping = 2,
  Done = 3,
  Failed = 4,
  Inactive = 5,
};

inline bool isActivityInProgress(SessionActivityStatus st) noexcept {
  return st == SessionActivityStatus::Running || st == SessionActivityStatus::Stopping;
}

struct SessionPanelRow {
  std::string id;
  std::string target_id;        // 如子会话 id / job id / 文件路径
  std::wstring title;
  std::wstring detail;
  std::wstring extra_detail;    // 展开态补充说明（任务描述 / 作业输出预览 / 环境完整路径）
  std::wstring trailing;
  std::string icon_png_path;    // 可选原生 PNG 图标路径（如 CUA 操控应用图标）
  SessionActivityStatus status = SessionActivityStatus::Inactive;
  bool clickable = false;
  bool blocked = false;         // 共享任务存在未解除的前置依赖
  int64_t started_at_ms = 0;
  int64_t finished_at_ms = 0;
  int64_t last_used_at_ms = 0;
};

struct SessionPanelSection {
  std::string id;               // "environment" | "forge" | "subagents" | "sidechats" | "team" | "jobs"
  int order = 0;
  std::wstring label;
  std::wstring count_summary;   // 可选自定义计数文案（如共享任务 "2 完成 · 1 进行中"）
  std::vector<SessionPanelRow> rows;
  int active_count = 0;         // Running + Stopping 计数（用于会话岛聚合）
  bool uncounted = false;       // 如单进程类来源，不展示数字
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

struct SessionJobSummary {
  std::string id;
  std::wstring command;
  bool running = false;
  int exit_code = 0;
  int64_t started_at_ms = 0;
  int64_t finished_at_ms = 0;
  std::wstring output_preview;
};

struct SessionActivityInputs {
  bool english = false;
  std::string session_id;
  std::string workspace_utf8;
  std::string environment_id;
  std::string environment_cwd;
  std::string forge_branch;
  std::string forge_pr_title;
  int forge_pr_number = 0;
  std::string forge_checks_rollup;
  const std::vector<SubagentSpawnRecord>* subagents = nullptr;
  const std::vector<SessionListRow>* all_sessions = nullptr;
  bool sidechat_enabled = false;
  const agent::TeamProjection* team = nullptr;
  const std::vector<SessionJobSummary>* jobs = nullptr;
  const std::vector<plugin::CuaSessionAppRow>* cua_apps = nullptr;
};

// 聚合当前活跃会话的环境、Forge、子智能体、侧栏对话、共享任务与后台任务，构建面板与会话岛快照
SessionPanelSnapshot buildSessionPanelSnapshot(const SessionActivityInputs& in);

// 将本机家目录前缀缩写为 "~" 以便单行展示
std::wstring abbreviateHomePathWide(std::string_view path_utf8);

}  // namespace dsh::ui
