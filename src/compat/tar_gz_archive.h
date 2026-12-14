#pragma once

#include "base/result.h"

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

namespace dsh::compat {

// 单文件流式重映射提取配置（如从 npm .tgz 仅提取单个可执行二进制到目标文件）
struct TarGzSingleFileRemap {
  std::string entry_path;           // 归档内归一化相对路径（若开启 strip_single_top_dir 则为剥离后的路径）
  std::filesystem::path dest_file;  // 目标落盘文件路径
  bool chmod_executable = true;     // POSIX 下自动设置 0755 可执行权限
};

// 流式 .tar.gz / .tgz 安全过滤解压选项
struct TarGzExtractOptions {
  uint64_t max_total_bytes = 256ULL * 1024ULL * 1024ULL;   // 保留文件累计解压字节上限
  uint64_t max_stream_bytes = 512ULL * 1024ULL * 1024ULL;  // 底层 gzip 解压流总字节上限（防压缩炸弹）
  size_t max_entries = 20000;                              // 归档条目数上限
  bool strip_single_top_dir = false;                       // 校验全部条目共享唯一顶层目录并剥离
  std::vector<std::string> include_prefixes;               // 仅保留指定前缀下的文件（为空且 include_exact_files 为空则全保留）
  std::vector<std::string> include_exact_files;            // 精确保留的相对路径（如 "LICENSE"）
  std::vector<std::string> exclude_paths;                  // 排除的精确路径或目录前缀（以 '/' 结尾）
  std::vector<std::string> required_files;                 // 解压结束后必须全部命中的相对路径（如 "LICENSE"）
  std::optional<TarGzSingleFileRemap> single_file_remap;   // 单文件流式直写模式（设置后仅提取该条目）
};

// 流式 gzip + POSIX ustar / PAX / GNU LongName 安全解压器：
// - 全程 64 KiB 分块流式解压直写磁盘，无整包驻留内存；
// - 严格拒绝反斜杠、空段、"."、".."、绝对路径、软链/硬链/设备节点与重复保留路径；
// - 可选输出与原版 upstream-skills/src/archive.ts 逐字节对齐的内容级 SHA-256 摘要。
class TarGzArchive {
public:
  static Result<void> extractFiltered(
      const std::filesystem::path& tar_gz_path,
      const std::filesystem::path& target_dir,
      const TarGzExtractOptions& options = {},
      std::string* out_content_sha256 = nullptr);
};

}  // namespace dsh::compat
