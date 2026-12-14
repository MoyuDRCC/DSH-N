#pragma once

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>

namespace dsh::exec {

enum class ShellKind : uint8_t {
  Pwsh7,        // PowerShell 7+ (pwsh.exe)
  PowerShell5,  // Windows PowerShell 5.1 (powershell.exe)
  Cmd,          // Windows Command Prompt (cmd.exe)
  PosixBash,    // Linux GNU Bash (/bin/bash)
  PosixSh,      // POSIX Bourne Shell (/bin/sh)
};

struct ShellRuntimeInfo {
  ShellKind kind = ShellKind::Cmd;
  std::string executable_path;
  std::string display_name;
  std::string ripgrep_path;  // 若宿主机存在 rg(.exe) 则缓存绝对路径供 grep 加速
};

// 启动期一次性探测宿主机最优可用 Shell（Windows 严格按 PowerShell 7 -> PowerShell 5.1 -> cmd.exe 降级）
const ShellRuntimeInfo& detectHostShellRuntime();

// 返回对齐原版 OTel 协议的 Shell 实现标识（"pwsh-7" | "pwsh-5" | "gnu-bash" | "other"）
std::string_view wireShellImplName(ShellKind kind) noexcept;

// 非阻塞返回已缓存的宿主机 Shell 版本号；首次调用在后台线程异步探测，不阻塞请求准备
std::string cachedHostShellVersion();

// 生成与当前实测 Shell 方言严格对齐的工具描述与系统提示词段落
std::string buildShellToolDescription(const ShellRuntimeInfo& info);
std::string buildShellPromptGuidance(const ShellRuntimeInfo& info);

#if defined(_WIN32)
// 构造零转义损坏的 Windows Shell 命令行：
// - PowerShell 7 / 5.1 默认采用 UTF-16LE -EncodedCommand，超长脚本自动落盘带 BOM 临时 .ps1 并返回路径供退出清理
// - cmd.exe 采用 /d /s /c 包装
std::wstring buildWindowsShellCommandLine(const ShellRuntimeInfo& info,
                                          std::string_view command_utf8,
                                          std::optional<std::filesystem::path>& out_temp_script);
#endif

}  // namespace dsh::exec
