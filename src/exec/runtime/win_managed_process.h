#pragma once

#include "agent/managed_process.h"

#include <windows.h>

#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>

namespace dsh::exec {

// 创建“读端支持 OVERLAPPED 异步取消、写端为普通可继承同步句柄”的私有管道
bool createWinOverlappedPipe(HANDLE& out_rd, HANDLE& out_wr);

// 查询进程创建时间（100ns FILETIME 刻度，供 PID 树清理校验防复用误杀）
uint64_t queryWinProcessCreationTime(HANDLE h_proc) noexcept;

// 构造单线程事件泵驱动的 Windows 受控进程句柄（支持有界管道排空与 MSIX 逃逸子进程树终止）
std::shared_ptr<agent::ManagedProcess> createWinManagedProcess(
    HANDLE job,
    HANDLE process,
    DWORD root_pid,
    uint64_t root_creation_time,
    HANDLE out_rd,
    HANDLE err_rd,
    std::optional<std::filesystem::path> temp_script,
    std::function<void()> on_destroy,
    size_t ring_cap);

// 尝试领取完全访问模式下的预热待命 pwsh 槽执行命令（未就绪或非 PowerShell 时返回 nullptr，并异步预热下一槽）
std::shared_ptr<agent::ManagedProcess> tryAcquireWarmWinPwsh(
    const std::filesystem::path& cwd_dir,
    std::string_view command_utf8,
    size_t max_output_bytes);

}  // namespace dsh::exec
