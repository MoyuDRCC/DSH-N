#pragma once

#include "base/result.h"
#include "agent/execution_world.h"

#include <cstdint>
#include <filesystem>
#include <memory>
#include <mutex>
#include <stop_token>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace dsh::exec {

enum class ShellControlOwner : uint8_t {
  Agent = 0,
  User = 1,
};

struct PersistentShellSnapshot {
  std::string id;
  std::string owner_session_id;
  std::string cwd;
  std::string last_command;
  std::string recent_output;
  bool alive = false;
  int exit_code = 0;
  ShellControlOwner control_owner = ShellControlOwner::Agent;
};

struct PersistentShellExecResult {
  int exit_code = 0;
  std::string output;
  std::string cwd;
  bool timed_out = false;
};

struct PersistentShellReadResult {
  std::string output;
  uint64_t cursor = 0;
  bool alive = false;
  int exit_code = 0;
};

// 跨平台持久有状态伪终端会话管理器（Windows ConPTY / Linux openpty）：
// 保持真实常驻交互式 Shell 进程，跨多次调用持久保留工作目录、环境变量、虚拟环境与交互式 REPL 状态。
class PersistentShellManager {
public:
  static PersistentShellManager& shared();

  PersistentShellManager() = default;
  ~PersistentShellManager();

  // workspace_root 为会话工作区根（受限模式下作为 workspace-write 的基础可写根）；省略时退化为 initial_cwd。
  // extra_writable_dirs / extra_readonly_subpaths 承接当前世界的沙箱附加目录（linked worktree 共享目录与只读 hooks 等）。
  Result<std::string> openSession(std::string_view owner_session_id,
                                  std::string_view initial_cwd,
                                  agent::SandboxMode sandbox_mode = agent::SandboxMode::DangerFullAccess,
                                  std::string_view workspace_root = {},
                                  const std::vector<std::string>& extra_writable_dirs = {},
                                  const std::vector<std::string>& extra_readonly_subpaths = {});

  // 获取或自动创建指定 Agent 会话绑定的默认持久 Shell（供 minimal 预设持久 Shell 复用）
  Result<std::string> ensureDefaultForSession(std::string_view owner_session_id,
                                              std::string_view initial_cwd,
                                              agent::SandboxMode sandbox_mode,
                                              std::string_view workspace_root = {},
                                              const std::vector<std::string>& extra_writable_dirs = {},
                                              const std::vector<std::string>& extra_readonly_subpaths = {});

  // 在持久终端中执行完整命令并等待哨兵返回退出码与最新工作目录
  Result<PersistentShellExecResult> execCommand(std::string_view term_id,
                                                std::string_view command,
                                                int64_t timeout_ms,
                                                std::stop_token stop);

  // 向持久伪终端发送原始按键/输入流（交互式 REPL / TUI 驱动）
  Result<void> sendInput(std::string_view term_id, std::string_view input, bool append_newline = true);

  // 增量或全量读取伪终端输出流（可选等待新输出到达）
  Result<PersistentShellReadResult> readOutput(std::string_view term_id,
                                               uint64_t& io_cursor,
                                               int64_t wait_ms,
                                               std::stop_token stop);

  // 向伪终端发送控制信号（SIGINT / EOF / SIGTERM / SIGKILL）
  Result<void> sendSignal(std::string_view term_id, std::string_view signal_name);

  // 查询/切换终端控制权归属（用户接管后阻断 Agent 写入，点击「交还给 Agent」恢复）
  ShellControlOwner controlOwner(std::string_view term_id) const;
  bool setControlOwner(std::string_view term_id, ShellControlOwner owner);
  Result<void> sendUserInput(std::string_view term_id, std::string_view input, bool append_newline = true);

  // 轻量查询终端归属会话 ID（不拷贝输出缓冲区）
  std::string ownerOf(std::string_view term_id) const;

  bool closeSession(std::string_view term_id);
  void closeByOwnerSession(std::string_view owner_session_id);
  void shutdownAll();

  std::vector<PersistentShellSnapshot> listSessions(std::string_view owner_session_id = {}) const;

private:
  struct ImplSession;

  mutable std::mutex mu_;
  uint64_t next_id_ = 0;
  std::unordered_map<std::string, std::shared_ptr<ImplSession>> sessions_;
  std::unordered_map<std::string, std::string> default_by_owner_;
};

}  // namespace dsh::exec
