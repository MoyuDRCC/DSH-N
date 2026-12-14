#pragma once

#include "base/result.h"

#include <nlohmann/json.hpp>

#include <filesystem>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

namespace dsh::exec {

struct PatchApplySummary {
  int added_files = 0;
  int updated_files = 0;
  int deleted_files = 0;
  std::string human_summary;
  nlohmann::json diffs = nlohmann::json::array();
  nlohmann::json operations = nlohmann::json::array();
  std::vector<std::string> affected_paths;
};

// 多文件原子补丁解析与执行器（同时兼容 *** Begin Patch 格式与标准 ---/+++ Unified Diff 格式）
// 采用两阶段提交：第一阶段全量在内存完成路径校验、ObservedFileTracker CAS 与 Hunk 定位，全部通过后再原子写盘
Result<PatchApplySummary> applyMultiFilePatch(
    std::string_view patch_text,
    std::string_view session_id,
    const std::function<Result<std::filesystem::path>(std::string_view raw_path, bool for_write)>& resolve_path);

}  // namespace dsh::exec
