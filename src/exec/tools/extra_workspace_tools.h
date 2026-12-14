#pragma once

#include "agent/execution_world.h"
#include "agent/tool.h"

#include <memory>

namespace dsh::exec::detail {

// 创建对齐原版与 Anthropic 规范的统一文件编辑工具 str_replace_editor（支持 view / create / str_replace / insert）
std::shared_ptr<agent::ITool> makeStrReplaceEditorTool(std::shared_ptr<agent::IExecutionWorld> default_world);

// 创建工作区依赖清单扫描工具 load_workspace_dependencies（支持 package.json / Cargo.toml / pyproject.toml / go.mod / CMakeLists.txt）
std::shared_ptr<agent::ITool> makeWorkspaceDependenciesTool(std::shared_ptr<agent::IExecutionWorld> default_world);

}  // namespace dsh::exec::detail
