#pragma once

#include "agent/tool.h"
#include "exec/tools/builtin_tools.h"

#include <memory>

namespace dsh::exec::detail {

// 创建支持 QuickJS-NG 异步 JS/TS 脚本编排（agent / parallel / parallel_map / pipeline / phase / log / call_tool / run_in_background）
// 与结构化 steps 双模式的统一 workflow 工具实例
std::shared_ptr<agent::ITool> makeWorkflowTool(agent::ToolRegistry* registry,
                                               std::shared_ptr<agent::IExecutionWorld> default_world);

}  // namespace dsh::exec::detail
