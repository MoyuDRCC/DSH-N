#pragma once

#include "base/result.h"

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace dsh::compat {

// 单个 Zstd 帧（或纯 .jsonl 分块）在磁盘文件中的精确字节跨度
struct ZstdFrameSpan {
  uint64_t file_offset = 0;
  uint32_t compressed_size = 0;
  bool is_salvaged_tail = false;
};

struct DecodedZstdFrames {
  std::vector<std::string> frames;  // 每个独立完整 Zstd 帧的明文
  size_t committed_bytes = 0;       // 已完整校验的输入字节偏移（尾帧截断时 < total_bytes）
  bool has_torn_tail = false;       // 末尾存在断电/强杀导致的残缺帧
};

struct ZstdStreamSummary {
  size_t frame_count = 0;
  size_t committed_bytes = 0;
  bool has_torn_tail = false;
  bool salvaged_tail_frame = false;
  bool stopped_early = false;
};

// 将一段明文压缩为带 4 字节 Content Checksum 的单个 Zstd 帧（精确对齐 dsh zstd.ts）
Result<std::string> compressZstdFrame(std::string_view plaintext, int compression_level = 3);

// 仅解压第一个 Zstd 帧（用于侧边栏快速扫描 SessionHeader，避免全文件解压）
Result<std::string> decompressFirstZstdFrame(std::span<const uint8_t> data);

// 逐帧流式解压并回调（复用单帧内存，避免超长会话一次性堆积数百 MB 明文）；回调返回 false 时提前终止扫描。
Result<ZstdStreamSummary> forEachZstdFrame(
    std::span<const uint8_t> data,
    const std::function<bool(size_t frame_index, std::string_view frame_text, bool is_salvaged_tail)>& on_frame);

// 逐帧流式解压并携带每帧在原始文件中的精确字节跨度，供构建随机按轮索引
Result<ZstdStreamSummary> forEachZstdFrameWithSpan(
    std::span<const uint8_t> data,
    const std::function<bool(size_t frame_index, const ZstdFrameSpan& span, std::string_view frame_text)>& on_frame);

// 以有界文件流缓冲（默认 256 KiB）逐帧扫描磁盘 Zstd 日志并支持 max_bytes 截止边界，避免整文件读入内存引发峰值
Result<ZstdStreamSummary> forEachZstdFileFrameWithSpan(
    const std::filesystem::path& native_path,
    const std::function<bool(size_t frame_index, const ZstdFrameSpan& span, std::string_view frame_text)>& on_frame,
    uint64_t max_bytes = UINT64_MAX);

// 按连续帧跨度表直接 seek 磁盘局部读取并解压（用于历史翻页 O(页) 按需解码）
Result<void> decompressZstdFileFrameRange(
    const std::filesystem::path& native_path,
    std::span<const ZstdFrameSpan> frame_spans,
    const std::function<bool(size_t local_index, std::string_view frame_text)>& on_frame);

// 扫描并校验全部 Zstd 帧；允许末尾单帧因崩溃截断并报告 committed_bytes，
// 但若首帧损坏或中间帧校验失败则 Fail-Closed 报错。
Result<DecodedZstdFrames> decompressAllZstdFrames(std::span<const uint8_t> data);

}  // namespace dsh::compat
