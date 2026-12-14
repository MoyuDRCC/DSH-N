#pragma once

#include <filesystem>
#include <optional>
#include <vector>

namespace dsh::exec {

// 经双向验证的链接 Git 工作树信息
struct LinkedWorktreeInfo {
  std::filesystem::path common_git_dir;   // 仓库共享的规范 .git 目录
  std::filesystem::path admin_dir;        // <common>/worktrees/<name> 管理目录
};

// 严格双向校验检测 workspace_root 是否为合法 linked Git worktree：
// 1. <root>/.git 为普通文件（<= 8 KiB）且含 gitdir: 指针指向 <common>/worktrees/<name>
// 2. <admin>/commondir 解析回 <common>，且 <admin>/gitdir 反向指向 <root>/.git
// 3. <common> 与 <root> 互不包含，且 <common> 包含 HEAD 文件、objects/ 与 refs/ 目录
std::optional<LinkedWorktreeInfo> detectLinkedWorktree(const std::filesystem::path& workspace_root);

// 收集用于沙箱写授权的共享 Git 目录（排除 hooks 防逃逸）
std::vector<std::filesystem::path> collectWorktreeSandboxWritableDirs(const LinkedWorktreeInfo& info);

}  // namespace dsh::exec
