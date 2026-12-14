#pragma once

#include "agent/execution_world.h"
#include "base/result.h"

#include <cstdint>
#include <filesystem>
#include <stop_token>
#include <string_view>

namespace dsh::exec {

// 平台沙箱同步命令执行原语（底层复用受控沙箱进程派生）
Result<agent::ProcessResult> runSandboxedCommand(const agent::ProcessRequest& req,
                                                 std::string_view workspace_root,
                                                 agent::SandboxMode mode,
                                                 std::stop_token stop);

#if defined(_WIN32)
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
