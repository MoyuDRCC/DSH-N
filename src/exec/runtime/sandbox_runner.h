#pragma once

#include "agent/execution_world.h"
#include "base/result.h"

#include <cstdint>
#include <filesystem>
#include <stop_token>
#include <string>
#include <string_view>
#include <vector>

namespace dsh::exec {

// 平台沙箱同步命令执行原语（底层复用受控沙箱进程派生）
Result<agent::ProcessResult> runSandboxedCommand(const agent::ProcessRequest& req,
                                                 std::string_view workspace_root,
                                                 agent::SandboxMode mode,
                                                 std::stop_token stop);

#if defined(_WIN32)
// 为 ConPTY 等 CreateProcessAsUserW 入口准备受限令牌（返回值为 HANDLE，调用方 CloseHandle）：
// workspace-write 为工作区、会话私有临时目录及额外可写目录（linked worktree 共享目录）写 capability-SID ACL；
// 只读子路径（如 common .git/hooks）绝不纳入写授权；read-only 只创建低完整性只读令牌。
// 两者都使用与普通沙箱进程一致的限制 SID 列表。临时目录的撤销与删除由调用方在会话结束时执行。
Result<void*> prepareWinRestrictedProcessToken(agent::SandboxMode mode,
                                               const std::filesystem::path& workspace_root,
                                               const std::filesystem::path& private_temp_dir,
                                               const std::vector<std::string>& extra_writable_dirs = {},
                                               const std::vector<std::string>& extra_readonly_subpaths = {});

struct WinSandboxGrantStats {
  uint64_t exact_skips = 0;
  uint64_t acl_applies = 0;
};

WinSandboxGrantStats winSandboxGrantStats() noexcept;
bool isCurrentProcessWriteRestricted() noexcept;
Result<void> provisionWinSandboxDirectory(const std::filesystem::path& dir, bool is_temp_dir = false);
void revokeWinSandboxDirectory(const std::filesystem::path& dir, bool is_temp_dir = false) noexcept;
void acquireWinSandboxSharedDir(const std::filesystem::path& dir) noexcept;
void releaseWinSandboxSharedDir(const std::filesystem::path& dir) noexcept;
void cleanupWinSandboxTempDir(const std::filesystem::path& temp_dir) noexcept;
void shutdownWinPwshStandbyPool() noexcept;
#endif

}  // namespace dsh::exec
