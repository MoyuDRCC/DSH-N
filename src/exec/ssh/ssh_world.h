#pragma once

#include "agent/execution_world.h"
#include "agent/interaction.h"
#include "exec/ssh/ssh_session_pool.h"

#include <atomic>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>

namespace dsh::exec::ssh {

class SshPatchFileSystem;

// 远程 SSH 工作区执行世界（对应工作区 URI "ssh://<host_id>/<remote_path>"）：
// - 所有路径解析保持纯正 POSIX '/' 与大小写敏感，并在 WorkspaceWrite 模式下执行 SFTP realpath 越界防御；
// - 与普通会话 ssh_* 工具共享 ObservedFileTracker 远程键（"ssh://<host_id>\0<canonical_sftp_path>"）；
// - 支持 SFTP 原子写、远程 rg/grep/find 搜索、受管 Exec 子进程与远程交互式 PTY。
class SshWorld final : public agent::IExecutionWorld {
public:
  SshWorld(std::shared_ptr<SshSessionPool> pool,
           std::string host_id,
           std::string remote_workspace_root,
           agent::SandboxMode mode = agent::SandboxMode::WorkspaceWrite,
           agent::IUserInteractionGate* default_gate = nullptr);

  std::string worldId() const override { return "ssh://" + host_id_; }
  std::string workspaceRoot() const override { return workspace_uri_; }
  std::string executionHostId() const override { return host_id_; }
  std::string executionHostRoot() const override { return remote_root_; }
  bool isRemote() const noexcept override { return true; }
  agent::SandboxMode sandboxMode() const override { return mode_.load(std::memory_order_acquire); }
  void setSandboxMode(agent::SandboxMode mode) override { mode_.store(mode, std::memory_order_release); }
  // 按获批提权目标模式克隆独立远端执行世界（共享连接池与主机根，复制 bwrap 探测缓存，不污染原会话世界）。
  std::shared_ptr<agent::IExecutionWorld> cloneForSandboxMode(agent::SandboxMode new_mode) const override;

  const std::string& hostId() const noexcept { return host_id_; }
  const std::string& remoteRootPath() const noexcept { return remote_root_; }
  // workspaceFiles 只读适配入口：调用方完成主机与根授权后再连接；连接本身不改变沙箱/世界，也不写远端。
  Result<std::shared_ptr<SshHostConnection>> connectWorkspaceFiles(std::stop_token stop = {}) const;

  Result<std::filesystem::path> resolveWorkspacePath(std::string_view raw_path, bool for_write) const override;
  Result<std::string> resolveWorldPath(std::string_view raw_path, bool for_write) const override;
  Result<agent::WorldFileStamp> statFile(std::string_view resolved_world_path) override;
  Result<std::shared_ptr<agent::ManagedProcess>> spawnProcess(const agent::ProcessRequest& req,
                                                              std::stop_token stop = {}) override;
  Result<std::unique_ptr<agent::IWorldPtySession>> openPtySession(
      std::string_view cwd,
      int cols,
      int rows,
      agent::IWorldPtySession::DataCallback on_data,
      agent::IWorldPtySession::ExitCallback on_exit) override;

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
  friend class SshPatchFileSystem;
  Result<std::shared_ptr<SshHostConnection>> connect(std::stop_token stop = {}) const;
  bool probeRemoteBwrap(const std::shared_ptr<SshHostConnection>& conn, std::stop_token stop) const;
  // 受限模式一律返回可执行的 bwrap 包裹命令；远端无可用 bwrap 时返回 SANDBOX_UNAVAILABLE，绝不回退裸跑。
  Result<std::string> wrapRemoteSandboxCommand(const std::shared_ptr<SshHostConnection>& conn,
                                               std::string_view raw_cmd,
                                               std::string_view canon_cwd,
                                               std::stop_token stop) const;
  Result<agent::ProcessResult> runTrustedRemoteCommand(const agent::ProcessRequest& req,
                                                       std::stop_token stop);
  Result<std::string> resolveCanonicalRemotePath(const std::shared_ptr<SshHostConnection>& conn,
                                                 std::string_view raw_path,
                                                 bool for_write) const;
  static agent::WorldFileStamp makeStampFromRemoteStat(const SshRemoteStat& st,
                                                       std::optional<uint64_t> fnv_hash = std::nullopt);
  static uint64_t computeFnv1a64(std::string_view bytes) noexcept;

  std::shared_ptr<SshSessionPool> pool_;
  std::string host_id_;
  std::string remote_root_;
  std::string workspace_uri_;
  std::atomic<agent::SandboxMode> mode_;
  agent::IUserInteractionGate* default_gate_ = nullptr;
  mutable std::mutex home_mu_;
  mutable std::string cached_remote_home_;
  mutable std::atomic<int> bwrap_probe_state_{0};  // 0=未探测, 1=可用, -1=不可用
};

}  // namespace dsh::exec::ssh
