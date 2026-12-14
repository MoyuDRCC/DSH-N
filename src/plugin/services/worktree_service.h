#pragma once

#include "base/result.h"

#include <nlohmann/json.hpp>

#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace dsh::plugin {

struct WorktreeBindingInfo {
  std::string session_id;
  std::string name;
  std::string branch;
  std::string base_commit;
  std::string worktree_path;
  std::string repo_root;
  std::string pr_summary;
  bool created = false;
};

struct WorktreeSnapshot {
  bool busy = false;
  std::unordered_map<std::string, WorktreeBindingInfo> by_session;
  std::vector<WorktreeBindingInfo> recent_worktrees;
};

// Git Worktree 与隔离分支工作区服务契约
class WorktreeService {
public:
  virtual ~WorktreeService() = default;
  virtual std::shared_ptr<const WorktreeSnapshot> snapshot() const = 0;
  virtual Result<WorktreeBindingInfo> enterWorktree(std::string_view session_id,
                                                    std::string_view source_workspace,
                                                    std::string_view name,
                                                    std::string_view from_ref) = 0;
  virtual Result<WorktreeBindingInfo> exitWorktree(std::string_view session_id) = 0;
  virtual void enterWorktreeAsync(std::string_view session_id,
                                  std::string_view source_workspace,
                                  std::string_view name,
                                  std::string_view from_ref,
                                  std::function<void(Result<WorktreeBindingInfo>)> on_done) = 0;
  virtual void exitWorktreeAsync(std::string_view session_id,
                                 std::function<void(Result<WorktreeBindingInfo>)> on_done) = 0;
  virtual void restoreSessionRecords(
      std::string_view session_id,
      const std::vector<std::pair<std::string, nlohmann::json>>& records) = 0;
  virtual void setRetainOnArchive(bool) {}
  virtual void setUiNotify(std::function<void()> cb) = 0;
};

}  // namespace dsh::plugin
