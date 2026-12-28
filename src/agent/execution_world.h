#pragma once

#include "agent/managed_process.h"
#include "base/result.h"
#include "base/utf.h"
#include "exec/world/patch_applier.h"

#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <vector>

namespace dsh::agent {

enum class SandboxMode : uint8_t {
  ReadOnly,
  WorkspaceWrite,
  DangerFullAccess,
};

inline SandboxMode parseSandboxMode(std::string_view s) noexcept {
  if (s == "read-only") return SandboxMode::ReadOnly;
  if (s == "danger-full-access" || s == "auto") return SandboxMode::DangerFullAccess;
  return SandboxMode::WorkspaceWrite;
}

inline constexpr std::string_view sandboxModeName(SandboxMode m) noexcept {
  switch (m) {
    case SandboxMode::ReadOnly:         return "read-only";
    case SandboxMode::WorkspaceWrite:   return "workspace-write";
    case SandboxMode::DangerFullAccess: return "danger-full-access";
  }
  return "workspace-write";
}

inline constexpr int sandboxModeRank(SandboxMode m) noexcept {
  switch (m) {
    case SandboxMode::ReadOnly:         return 0;
    case SandboxMode::WorkspaceWrite:   return 1;
    case SandboxMode::DangerFullAccess: return 2;
  }
  return 1;
}

// 判断调用请求的 sandbox_permissions 是否严格宽于当前生效沙箱模式（等于或弱于当前模式免审批）
inline bool isStrictlyWiderSandboxRequest(std::string_view requested_sp,
                                          SandboxMode effective) noexcept {
  if (requested_sp.empty() || requested_sp == "use_default") return false;
  if (requested_sp == "danger-full-access" || requested_sp == "require_escalated") {
    return sandboxModeRank(SandboxMode::DangerFullAccess) > sandboxModeRank(effective);
  }
  if (requested_sp == "workspace-write") {
    return sandboxModeRank(SandboxMode::WorkspaceWrite) > sandboxModeRank(effective);
  }
  return false;
}

// 按请求的 sandbox_permissions 解析单次放宽后的目标模式（仅放宽、绝不收窄）
inline SandboxMode sandboxModeForRequest(std::string_view requested_sp,
                                         SandboxMode current) noexcept {
  if (requested_sp == "danger-full-access" || requested_sp == "require_escalated") {
    return SandboxMode::DangerFullAccess;
  }
  if (requested_sp == "workspace-write" && current == SandboxMode::ReadOnly) {
    return SandboxMode::WorkspaceWrite;
  }
  return current;
}

inline std::string normalizePermissionPreset(std::string_view preset) {
  if (preset == "read-only" || preset == "workspace-write" ||
      preset == "danger-full-access" || preset == "auto") {
    return std::string(preset);
  }
  return "workspace-write";
}

// auto 预设解除 OS 沙箱限制（danger-full-access），改由 AutoReview 逐条裁决
inline SandboxMode sandboxModeForPermissionPreset(std::string_view preset) noexcept {
  if (preset == "read-only") return SandboxMode::ReadOnly;
  if (preset == "danger-full-access" || preset == "auto") return SandboxMode::DangerFullAccess;
  return SandboxMode::WorkspaceWrite;
}

// danger-full-access 无需审批（"never"），auto 走自动审核（"auto"），其余按需审批（"on-request"）
inline std::string approvalPolicyForPermissionPreset(std::string_view preset) {
  if (preset == "danger-full-access") return "never";
  if (preset == "auto") return "auto";
  return "on-request";
}

struct FsReadRequest {
  std::string path;
  int start_line = 1;       // 1-based inclusive
  int end_line = 0;         // 0 = until EOF (bounded by max_bytes)
  size_t max_bytes = 256u * 1024u;
  std::string session_id;   // 非空时登记文件观测快照
};

struct FsReadResult {
  std::string resolved_path;
  std::string content;
  int total_lines = 0;
  bool truncated = false;
};

struct FsWriteRequest {
  std::string path;
  std::string content;
  bool create_dirs = true;
  std::string session_id;   // 非空时执行先读后覆写门禁
};

struct FsEditRequest {
  std::string path;
  std::string target;
  std::string replacement;
  bool replace_all = false;
  std::string session_id;   // 非空时执行文件观测 CAS 校验
};

struct FsEditResult {
  std::string resolved_path;
  int replacements = 0;
  std::string unified_diff;
  std::string old_normalized;
  std::string new_normalized;
  std::string before_text;
  std::string after_text;
};

struct DirEntry {
  std::string name;
  std::string path;
  bool is_dir = false;
  uint64_t size_bytes = 0;
};

struct SearchRequest {
  std::string pattern;
  std::string sub_path;          // 相对或绝对子路径，空表示工作区根
  bool case_sensitive = true;
  bool is_glob = false;
  size_t max_results = 200;
  std::string file_glob;         // grep 模式可选文件名过滤
  int context_lines = 0;         // grep 模式可选上下文行数
  bool use_regex = true;         // grep 模式启用正则匹配
};

struct SearchMatch {
  std::string path;
  int line = 0;
  std::string snippet;
};

struct ProcessRequest {
  std::string command;
  std::string cwd;               // 空则使用工作区根
  int64_t timeout_ms = 60'000;
  size_t max_output_bytes = 512u * 1024u;
  bool allow_network = true;
  std::string sandbox_temp_dir;                   // 会话私有沙箱临时目录（空则按需分配单次私有目录）
  std::vector<std::string> extra_writable_dirs;   // 沙箱额外可写目录（如 linked git worktree 共享目录）
  std::vector<std::string> extra_readonly_subpaths;  // 强制只读子路径（如 Linux bwrap 下的 .git/hooks）
};

struct ProcessResult {
  int exit_code = -1;
  std::string stdout_text;
  std::string stderr_text;
  bool timed_out = false;
  bool cancelled = false;
};

// 执行世界宿主 Shell 与沙箱事实（供 session-log-deepseek environment 字段上报，避免反向依赖 dsh_exec）
struct WorldExecutionFacts {
  std::string shell_impl;           // "pwsh-7" | "pwsh-5" | "gnu-bash" | "other"
  std::string shell_version;        // 例如 "7.4.6"（异步就绪前可为空）
  std::string sandbox_runner;       // "windows-acl" | "bwrap" | "landlock"
  std::string sandbox_enforcement;  // "full" | "partial"
};

// 执行世界依赖倒置契约（由 dsh::agent 定义，上层 LocalWorld 或远端执行世界实现）
class IExecutionWorld {
public:
  virtual ~IExecutionWorld() = default;
  virtual std::string worldId() const = 0;
  virtual std::string workspaceRoot() const = 0;
  virtual bool isRemote() const noexcept { return false; }
  // 执行主机坐标：本地世界返回空 id（executionHostRoot 默认回落到 workspaceRoot）；
  // 远端世界返回提供方拥有的稳定 handle 与主机上的绝对根（DSH-N 私有 SSH 分别为配置 id 与远端 POSIX 根）。
  virtual std::string executionHostId() const { return {}; }
  virtual std::string executionHostRoot() const { return workspaceRoot(); }
  virtual SandboxMode sandboxMode() const = 0;
  virtual void setSandboxMode(SandboxMode mode) = 0;
  // 按目标模式克隆独立执行世界（供单次提权继承）；未实现的世界返回空，保持原会话策略
  virtual std::shared_ptr<IExecutionWorld> cloneForSandboxMode(SandboxMode /*mode*/) const {
    return nullptr;
  }
  virtual WorldExecutionFacts executionFacts() const { return {}; }
  // 会话环境额外可写根（仅 WorkspaceWrite 生效）；远端世界忽略，本地世界替换授权且只作用于本世界。
  virtual void setSessionEnvironmentWritableRoots(const std::vector<std::string>& /*roots*/) {}

  virtual Result<std::filesystem::path> resolveWorkspacePath(std::string_view raw_path, bool for_write) const = 0;
  virtual Result<std::string> resolveWorldPath(std::string_view raw_path, bool for_write) const {
    auto p = resolveWorkspacePath(raw_path, for_write);
    if (!p) return p.error();
    return utf::wideToUtf8(p->wstring());
  }
  // 将宿主文件系统路径映射为当前执行世界内可读路径（远端 SSH 等不可达世界返回 nullopt）
  virtual std::optional<std::string> processPathFromHostPath(std::string_view /*host_path*/) const {
    return std::nullopt;
  }
  virtual Result<WorldFileStamp> statFile(std::string_view /*resolved_world_path*/) {
    return Error::make(ErrorDomain::Tool, "STAT_UNSUPPORTED", "statFile is not implemented by this world");
  }
  virtual Result<std::shared_ptr<ManagedProcess>> spawnProcess(const ProcessRequest& /*req*/,
                                                               std::stop_token /*stop*/ = {}) {
    return Error::make(ErrorDomain::Tool, "SPAWN_UNSUPPORTED", "spawnProcess is not implemented by this world");
  }
  virtual Result<std::unique_ptr<IWorldPtySession>> openPtySession(
      std::string_view /*cwd*/,
      int /*cols*/,
      int /*rows*/,
      IWorldPtySession::DataCallback /*on_data*/,
      IWorldPtySession::ExitCallback /*on_exit*/) {
    return Error::make(ErrorDomain::Tool, "PTY_UNSUPPORTED", "openPtySession is not implemented by this world");
  }

  virtual Result<FsReadResult> readFile(const FsReadRequest& req) = 0;
  virtual Result<std::string> readBinaryFile(std::string_view /*raw_path*/, size_t /*max_bytes*/) {
    return Error::make(ErrorDomain::Tool, "BINARY_READ_UNSUPPORTED",
                       "readBinaryFile is not implemented by this world");
  }
  virtual Result<std::string> writeFile(const FsWriteRequest& req) = 0;
  virtual Result<FsEditResult> editFile(const FsEditRequest& req) = 0;
  virtual Result<std::vector<DirEntry>> listDir(std::string_view path) = 0;
  virtual Result<std::vector<SearchMatch>> searchFiles(const SearchRequest& req, std::stop_token stop) = 0;
  virtual Result<ProcessResult> runCommand(const ProcessRequest& req, std::stop_token stop) = 0;
  virtual Result<std::string> gitDiff(std::string_view extra_args, std::stop_token stop) = 0;
  // 多文件原子补丁：本地世界用本机文件系统后端，SSH 世界用 SFTP 后端；未实现的世界明确拒绝。
  // 追加在接口末尾，保持既有虚函数表槽位不变。
  virtual Result<exec::PatchApplySummary> applyPatch(std::string_view /*patch_text*/, std::string_view /*session_id*/) {
    return Error::make(ErrorDomain::Tool, "PATCH_UNSUPPORTED", "apply_patch is not supported by this execution world");
  }
};

}  // namespace dsh::agent
