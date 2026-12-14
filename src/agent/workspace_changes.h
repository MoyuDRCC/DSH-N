#pragma once

#include "compat/session_types.h"

#include <cstdint>
#include <optional>
#include <stop_token>
#include <string>
#include <unordered_map>

namespace dsh::agent {

// 默认单条 git 快照/diff 命令硬超时（对齐原版 workspace-changes.timeoutMs = 3000）
inline constexpr int64_t kDefaultWorkspaceChangesTimeoutMs = 3000;

// 回合级本地 Git 工作区变更追踪器：
// - 回合开始记录工作树状态快照；
// - 回合结束对比净变化并生成 workspace/changes 事件；
// - 单条 git 命令超过 timeout_ms 立即终止并跳过本轮卡片，防止大仓库阻塞工具调用。
class TurnWorkspaceChangesTracker {
public:
  explicit TurnWorkspaceChangesTracker(std::string workspace_root,
                                       int64_t timeout_ms = kDefaultWorkspaceChangesTimeoutMs);

  void captureBaseline(std::stop_token stop);
  std::optional<compat::SessionEvent> buildTurnChangesEvent(int turn,
                                                            int64_t now_ms,
                                                            std::stop_token stop) const;

private:
  struct FileSnap {
    std::string status;  // porcelain XY 状态码
    int added = 0;
    int removed = 0;
  };

  bool captureSnapshot(std::unordered_map<std::string, FileSnap>& out, std::stop_token stop) const;

  std::string workspace_root_;
  int64_t timeout_ms_ = kDefaultWorkspaceChangesTimeoutMs;
  bool baseline_ok_ = false;
  std::unordered_map<std::string, FileSnap> baseline_;
};

}  // namespace dsh::agent
