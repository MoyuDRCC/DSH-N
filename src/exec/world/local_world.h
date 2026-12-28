#pragma once

#include "agent/execution_world.h"

#include <atomic>
#include <filesystem>
#include <mutex>
#include <vector>

namespace dsh::exec {

class LocalWorld final : public agent::IExecutionWorld {
public:
  explicit LocalWorld(std::filesystem::path workspace_root,
                      agent::SandboxMode mode = agent::SandboxMode::WorkspaceWrite);
  ~LocalWorld() override;

  std::string worldId() const override { return "local"; }
  std::string workspaceRoot() const override;
  agent::SandboxMode sandboxMode() const override { return mode_.load(std::memory_order_acquire); }
  void setSandboxMode(agent::SandboxMode mode) override { mode_.store(mode, std::memory_order_release); }
  agent::WorldExecutionFacts executionFacts() const override;
  void addWritableRoot(std::filesystem::path root_dir);
  // 每步刷新会话环境候选根：只替换会话字段，不动 addWritableRoot 的全局根。
  void setAdditionalWritableRoots(const std::vector<std::string>& roots);
  void setSessionEnvironmentWritableRoots(const std::vector<std::string>& roots) override {
    setAdditionalWritableRoots(roots);
  }
  // 受限子进程（含持久 PTY）需继承的额外沙箱目录：linked worktree 共享可写目录与必须保持只读的子路径（如 common .git/hooks）。
  std::vector<std::string> sandboxExtraWritableDirs() const;
  std::vector<std::string> sandboxExtraReadonlySubpaths() const;
  // 按目标沙箱模式构造单次放宽克隆并保留附加可写目录，避免修改共享/缓存的常驻 World
  std::shared_ptr<LocalWorld> cloneWithSandboxMode(agent::SandboxMode new_mode) const;
  std::shared_ptr<agent::IExecutionWorld> cloneForSandboxMode(agent::SandboxMode new_mode) const override {
    return cloneWithSandboxMode(new_mode);
  }
  // 按工具参数 sandbox_permissions 解析单次放宽后的本地执行世界（仅放宽、绝不收窄）
  static std::shared_ptr<agent::IExecutionWorld> resolveEscalated(
      const std::shared_ptr<agent::IExecutionWorld>& base,
      std::string_view sandbox_permissions);

  Result<std::filesystem::path> resolveWorkspacePath(std::string_view raw_path, bool for_write) const override;
  // 本机执行世界可直接访问宿主路径
  std::optional<std::string> processPathFromHostPath(std::string_view host_path) const override;
  Result<agent::WorldFileStamp> statFile(std::string_view resolved_world_path) override;
  Result<std::shared_ptr<agent::ManagedProcess>> spawnProcess(const agent::ProcessRequest& req,
                                                              std::stop_token stop = {}) override;
  Result<agent::FsReadResult> readFile(const agent::FsReadRequest& req) override;
  Result<std::string> readBinaryFile(std::string_view raw_path, size_t max_bytes) override;
  Result<std::string> writeFile(const agent::FsWriteRequest& req) override;
  Result<agent::FsEditResult> editFile(const agent::FsEditRequest& req) override;
  Result<PatchApplySummary> applyPatch(std::string_view patch_text, std::string_view session_id) override;
  Result<std::vector<agent::DirEntry>> listDir(std::string_view path) override;
  Result<std::vector<agent::SearchMatch>> searchFiles(const agent::SearchRequest& req, std::stop_token stop) override;
  Result<agent::ProcessResult> runCommand(const agent::ProcessRequest& req, std::stop_token stop) override;
  Result<std::string> gitDiff(std::string_view extra_args, std::stop_token stop) override;

private:
  agent::ProcessRequest enrichSandboxProcessRequest(const agent::ProcessRequest& req) const;

  std::filesystem::path root_;
  std::filesystem::path sandbox_temp_dir_;
  std::vector<std::filesystem::path> worktree_writable_dirs_;
  std::vector<std::filesystem::path> worktree_readonly_subpaths_;
  std::atomic<agent::SandboxMode> mode_;
  mutable std::mutex extra_roots_mu_;
  std::vector<std::filesystem::path> additional_writable_roots_;  // 全局 --add-writable-root / 用户根
  std::vector<std::filesystem::path> session_environment_writable_roots_;  // 本会话环境跟随的候选根
};

}  // namespace dsh::exec
