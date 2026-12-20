#pragma once

#include "base/result.h"

#include <nlohmann/json.hpp>

#include <filesystem>
#include <functional>
#include <optional>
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

// 补丁引擎依赖的文件系统后端：封装路径解析、读取、原子写、删除/重命名与先读后改 CAS。
// 本地 LocalWorld 使用本机文件系统与 ObservedFileTracker；SshWorld 使用 SFTP 原语与远端观测键。
// Target::display 用于摘要/差异/错误信息中展示；Target::key 仅用于补丁内重复目标检测（POSIX 大小写敏感）。
class PatchFileSystem {
public:
  struct Target {
    std::string display;
    std::string key;
  };

  virtual ~PatchFileSystem() = default;
  virtual Result<Target> resolve(std::string_view raw_path, bool for_write) = 0;
  virtual Result<void> verifyForWrite(std::string_view session_id, const Target& target) = 0;
  virtual Result<void> verifyForEdit(std::string_view session_id, const Target& target) = 0;
  // nullopt 表示文件不存在/不可打开（Delete 容错）；远端 I/O 错误以 error 返回。
  virtual Result<std::optional<std::string>> readFile(const Target& target) = 0;
  virtual Result<bool> exists(const Target& target) = 0;
  virtual Result<bool> sameFile(const Target& a, const Target& b) = 0;
  virtual Result<void> writeAtomic(const Target& target, std::string_view content) = 0;
  // 移动时写出目标：默认等同 writeAtomic；远端后端可借此保留源文件权限位。
  virtual Result<void> writeMovedAtomic(const Target& /*from*/, const Target& to, std::string_view content) {
    return writeAtomic(to, content);
  }
  virtual Result<void> deleteFile(const Target& target) = 0;
  virtual Result<void> renameFile(const Target& from, const Target& to) = 0;
  virtual void recordObservation(std::string_view session_id, const Target& target) = 0;
  // 仅本地 Windows 大小写不敏感文件系统需要保留用户请求的目标文件名大小写。
  virtual Result<Target> adjustMoveDestination(const Target& dest, std::string_view /*raw_move_path*/) {
    return dest;
  }
};

using PatchPathResolver = std::function<Result<std::filesystem::path>(std::string_view raw_path, bool for_write)>;

// 文件系统无关的两阶段引擎（同时兼容 *** Begin Patch 格式与标准 ---/+++ Unified Diff 格式）：
// 第一阶段全量在内存完成路径校验、CAS 与 hunk 定位，任一失败不写入；第二阶段逐文件原子提交，
// 与既有本地语义一致：提交开始后遇到失败不回滚已完成的操作。
Result<PatchApplySummary> applyMultiFilePatch(std::string_view patch_text,
                                              std::string_view session_id,
                                              PatchFileSystem& file_system);

// 本地文件系统便捷重载（保持既有调用方接口）：基于 resolve_path 回调、本机原子写与 ObservedFileTracker。
Result<PatchApplySummary> applyMultiFilePatch(std::string_view patch_text,
                                              std::string_view session_id,
                                              const PatchPathResolver& resolve_path);

}  // namespace dsh::exec
