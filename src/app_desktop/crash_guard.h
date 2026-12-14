#pragma once

#include <cstddef>
#include <filesystem>

namespace dsh::app {

using CrashCleanupFn = void (*)() noexcept;

// 安装进程级崩溃转储守卫（启动期预创建目录、预清理旧转储并预加载 dbghelp，崩溃瞬间零锁零堆分配写 .dmp）
void installCrashGuard(const std::filesystem::path& dump_dir, size_t max_retained = 5);

// 注册/清除崩溃后无锁紧急清理函数指针（如释放按住键鼠，传 nullptr 注销）
void setCrashCleanupHook(CrashCleanupFn hook) noexcept;

}  // namespace dsh::app
