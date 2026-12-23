#pragma once

#include <cstddef>
#include <filesystem>

namespace dsh::app {

using CrashCleanupFn = void (*)() noexcept;

// 安装进程级崩溃转储守卫（启动期预创建目录、预清理旧转储并预加载 dbghelp，崩溃瞬间零锁零堆分配写 .dmp）
void installCrashGuard(const std::filesystem::path& dump_dir, size_t max_retained = 5);

// 注册/清除崩溃后无锁紧急清理函数指针（如释放按住键鼠，传 nullptr 注销）
void setCrashCleanupHook(CrashCleanupFn hook) noexcept;

// 崩溃报告与转储落盘后显示的恢复面板回调（应用层提供：重启 / 禁用插件重启 / 退出 / 打开报告）；传 nullptr 注销。
using CrashRecoveryFn = void (*)(const char* message, const wchar_t* report_path);
void setCrashRecoveryHook(CrashRecoveryFn hook) noexcept;

// 标记原生崩溃报告的 phase：false=启动期（默认），true=主窗口与运行时已就绪。
void setCrashGuardRunning(bool running) noexcept;

// 设置可读崩溃报告头的 locale 标识（静态存储的字符串，如 "zh-CN"）；须在崩溃前调用。
void setCrashGuardLocale(const char* locale) noexcept;

}  // namespace dsh::app
