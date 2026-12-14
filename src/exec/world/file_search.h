#pragma once

#include "agent/execution_world.h"
#include "base/result.h"

#include <filesystem>
#include <stop_token>
#include <vector>

namespace dsh::exec {

// 本地工作区文件检索与内容搜索统一实现：
// - 宿主存在 rg.exe / rg 时优先通过无 Shell 的直连参数通道执行
// - 无 rg 时采用 QuickJS-NG libregexp 引擎与多线程流式行扫描执行
Result<std::vector<agent::SearchMatch>> searchLocalFiles(
    const std::filesystem::path& workspace_root,
    const std::filesystem::path& resolved_target,
    const agent::SearchRequest& req,
    std::stop_token stop);

}  // namespace dsh::exec
