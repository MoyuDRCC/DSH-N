#pragma once

#include "agent/ptc_runtime.h"

#include <memory>

namespace dsh::exec {

// 创建基于独立 dsh_ptc_worker.exe 子进程（QuickJS-NG + 可擦除 TS 编译器）的进程隔离 PTC 运行时
std::shared_ptr<agent::IPtcRuntime> makeQuickJsPtcRuntime();

// 返回当前所有常驻 PTC 会话 QuickJS 运行时的累计堆占用字节数（供性能压测校验）
size_t quickJsPtcTotalMemoryBytes();

}  // namespace dsh::exec
