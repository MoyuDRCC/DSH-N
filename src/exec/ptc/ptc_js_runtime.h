#pragma once

#include "agent/ptc_runtime.h"

#include <memory>

namespace dsh::exec {

// 创建基于 QuickJS-NG 与内嵌可擦除 TypeScript 编译器的 PTC 运行时
std::shared_ptr<agent::IPtcRuntime> makeQuickJsPtcRuntime();

// 返回当前所有常驻 PTC 会话 QuickJS 运行时的累计堆占用字节数（供性能压测校验）
size_t quickJsPtcTotalMemoryBytes();

}  // namespace dsh::exec
