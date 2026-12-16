#pragma once

#include "base/result.h"

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <functional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace dsh::compat {

struct ZipLimits {
  size_t max_entries = 2000;
  uint64_t max_single_bytes = 128ULL * 1024ULL * 1024ULL;
  uint64_t max_total_bytes = 256ULL * 1024ULL * 1024ULL;
  uint64_t max_archive_bytes = 256ULL * 1024ULL * 1024ULL;
  bool verify_crc = true;
};

struct ZipEntryInfo {
  std::string name;
  uint16_t method = 0;
  uint32_t crc32_val = 0;
  uint64_t comp_size = 0;
  uint64_t uncomp_size = 0;
  uint32_t ext_attr = 0;
  uint64_t local_hdr_offset = 0;
};

// 统一流式 ZIP / ZIP64 只读器：
// - 仅定位并解析文件末尾 EOCD / ZIP64 EOCD 与中央目录，零整包内存驻留；
// - 支持 64 位条目大小与偏移（支持最大 5 GiB DeepSeek 账号导出归档与超大 .dshn 包）；
// - 按 64 KiB 分块流式解压并实时度量解压字节数，防御伪造未压缩大小的压缩炸弹。
class ZipFileReader {
public:
  ZipFileReader() = default;
  ~ZipFileReader() = default;
  ZipFileReader(const ZipFileReader&) = delete;
  ZipFileReader& operator=(const ZipFileReader&) = delete;
  ZipFileReader(ZipFileReader&&) noexcept = default;
  ZipFileReader& operator=(ZipFileReader&&) noexcept = default;

  static Result<ZipFileReader> open(const std::filesystem::path& zip_path, ZipLimits limits = {});

  const std::vector<ZipEntryInfo>& entries() const noexcept { return entries_; }
  const ZipEntryInfo* findEntry(std::string_view normalized_name) const noexcept;
  bool contains(std::string_view normalized_name) const noexcept { return findEntry(normalized_name) != nullptr; }

  // 按需定位并流式解压单个条目（同步校验单条上限、累计配额与 CRC32）
  Result<std::string> readEntryString(const ZipEntryInfo& entry);
  Result<std::vector<uint8_t>> readEntryBytes(const ZipEntryInfo& entry);
  Result<std::vector<uint8_t>> readEntryBytesByName(std::string_view normalized_name);

  // 按 64 KiB 分块流式解压单个条目并直写目标文件（同步拦截软链、校验 CRC32 与单条/累计字节限额）
  Result<void> extractEntryToFile(const ZipEntryInfo& entry, const std::filesystem::path& dest_path);

private:
  template <typename SinkFn>
  Result<void> streamEntryToSink(const ZipEntryInfo& entry, SinkFn&& sink);
  std::ifstream file_;
  uint64_t file_size_ = 0;
  ZipLimits limits_;
  uint64_t cumulative_uncompressed_ = 0;
  std::vector<ZipEntryInfo> entries_;
  std::unordered_map<std::string, size_t> index_by_name_;
};

// 免全量解压按需读取 ZIP 中指定相对路径条目内容（用于 .dshn 安装前元信息预览）
Result<std::unordered_map<std::string, std::string>> readZipEntries(
    const std::filesystem::path& zip_path,
    const std::vector<std::string>& wanted_paths,
    ZipLimits limits = {});

// 安全校验并解压 ZIP 归档至目标目录（校验路径穿越、CRC32 与大小上限，Linux 自动为 bin/ 赋予执行权限）
Result<void> extractZipToDirectory(
    const std::filesystem::path& zip_path,
    const std::filesystem::path& target_dir,
    ZipLimits limits = {});

// 判断路径扩展名是否属于已压缩格式（图片/压缩包/音视频/PDF/Office 文档等），用于决定 ZIP Store 直写策略
bool isPrecompressedZipPath(std::string_view path) noexcept;

// 流式 ZIP / ZIP64 写入器：
// - 按 64 KiB 分块流式 Raw Deflate 与增量 CRC32 直写目标文件，零整文件双倍内存峰值；
// - 支持 Store (method=0) 直写以跳过已压缩图片与压缩包的无效压缩；
// - 条目大小、偏移或总数达到 32/16 位边界时自动写入标准 ZIP64 扩展块与 ZIP64 EOCD/Locator；
// - 析构时若未成功调用 finish() 自动清理半成品文件。
class ZipStreamWriter {
public:
  ZipStreamWriter() = default;
  ~ZipStreamWriter();
  ZipStreamWriter(const ZipStreamWriter&) = delete;
  ZipStreamWriter& operator=(const ZipStreamWriter&) = delete;
  ZipStreamWriter(ZipStreamWriter&& other) noexcept;
  ZipStreamWriter& operator=(ZipStreamWriter&& other) noexcept;

  static Result<ZipStreamWriter> open(const std::filesystem::path& out_zip_path);

  Result<void> addBufferEntry(std::string_view zip_rel_path,
                              std::span<const uint8_t> data,
                              bool store_only = false,
                              uint32_t ext_attr = (0100644u << 16));

  Result<void> addFileEntry(std::string_view zip_rel_path,
                            const std::filesystem::path& host_path,
                            bool store_only = false,
                            uint32_t ext_attr = (0100644u << 16));

  // 增量写入回调：producer 反复调用 sink(chunk) 推送字节，实现零整文件内存拷贝的真流式压缩
  Result<void> addStreamedEntry(
      std::string_view zip_rel_path,
      const std::function<Result<void>(const std::function<Result<void>(std::span<const uint8_t>)>& sink)>& producer,
      bool store_only = false,
      uint32_t ext_attr = (0100644u << 16));

  Result<void> finish();

  uint64_t bytesWritten() const noexcept { return offset_; }

private:
  struct WrittenEntry {
    std::string name;
    uint16_t method = 0;
    uint32_t crc32_val = 0;
    uint64_t comp_size = 0;
    uint64_t uncomp_size = 0;
    uint32_t ext_attr = 0;
    uint64_t local_hdr_offset = 0;
    bool lfh_zip64 = false;
  };

  template <typename ProduceFn>
  Result<void> writeStreamedEntry(std::string_view zip_rel_path,
                                  uint64_t expected_uncomp_size,
                                  bool store_only,
                                  uint32_t ext_attr,
                                  ProduceFn&& produce);
  void cleanupPartial() noexcept;

  std::filesystem::path out_path_;
  std::filesystem::path tmp_path_;
  std::ofstream fout_;
  uint64_t offset_ = 0;
  bool open_ = false;
  bool finished_ = false;
  bool failed_ = false;
  std::vector<WrittenEntry> entries_;
  std::unordered_set<std::string> seen_names_;
};

// 将源目录打包为标准 Deflate ZIP 归档（支持 UTF-8 文件名与跨平台可执行权限标记）
Result<void> packDirectoryToZip(
    const std::filesystem::path& src_dir,
    const std::filesystem::path& out_zip_path);

}  // namespace dsh::compat
