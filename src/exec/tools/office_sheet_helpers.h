#pragma once

#include "base/result.h"
#include "compat/xlsx_reader.h"

#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace dsh::exec::detail {

// 0-based 闭区间电子表格区域（-1 表示该边界未限定，自动对齐工作表有效范围）
struct A1Range {
  int r0 = 0;
  int c0 = 0;
  int r1 = -1;
  int c1 = -1;
};

// 解析标准 A1 区域表达式（支持 A1:H40、B2、A:D、1:20）
Result<A1Range> parseA1Range(std::string_view expr);

// 按名称查找工作表（空名返回首表；优先精确匹配，回退 ASCII 大小写不敏感匹配）
Result<const compat::XlsxSheet*> findXlsxSheet(const compat::XlsxWorkbook& wb,
                                               std::string_view sheet_name);

// 将指定工作表与区域直接导出为标准 RFC 4180 UTF-8 CSV（零 LibreOffice 依赖）
Result<void> exportXlsxSheetToCsv(const compat::XlsxSheet& sheet,
                                  const std::optional<A1Range>& range,
                                  const std::filesystem::path& out_csv);

// 将指定工作表与区域（含合并单元格与行列标头）生成干净的自包含打印 HTML，供 soffice 定向渲染为 PDF
Result<void> renderXlsxAreaToHtml(const compat::XlsxSheet& sheet,
                                  const std::optional<A1Range>& range,
                                  const std::filesystem::path& out_html);

// 扫描 OOXML 文档（docx/xlsx/pptx）声明的字体，与本机已安装字体比对并返回缺失字体列表
std::vector<std::string> detectMissingFontsInOoxml(const std::filesystem::path& local_file,
                                                   std::string_view ext);

}  // namespace dsh::exec::detail
