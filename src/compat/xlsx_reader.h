#pragma once

#include "base/result.h"

#include <cstdint>
#include <filesystem>
#include <span>
#include <string>
#include <vector>

namespace dsh::compat {

struct XlsxCell {
  int row = 0;          // 0-based
  int col = 0;          // 0-based
  std::string text;     // 展示文本（UTF-8）
  std::string formula;  // 可选公式（不含前导 '=' 或保留原样）
  bool numeric = false;
};

struct XlsxMergeRange {
  int r0 = 0;
  int c0 = 0;
  int r1 = 0;
  int c1 = 0;
};

struct XlsxSheet {
  std::string name;
  int max_row = 0;
  int max_col = 0;
  std::vector<XlsxCell> cells;
  std::vector<XlsxMergeRange> merges;
};

struct XlsxWorkbook {
  std::vector<XlsxSheet> sheets;
};

// 解析 OOXML .xlsx 工作簿（ZIP Central Directory + zlib inflate + 轻量 XML 解析，受 10000 条目与 128 MiB 解压配额保护）
Result<XlsxWorkbook> parseXlsxBytes(std::span<const uint8_t> archive_bytes);
Result<XlsxWorkbook> loadXlsxFile(const std::filesystem::path& path);

}  // namespace dsh::compat
