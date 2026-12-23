#pragma once

namespace dsh::llm::detail {

// provider_catalog.cpp 的解析器使用由生成器写入 provider_catalog_table.cpp 的两段目录表。
extern const char* const kCatalogTablePart1;
extern const char* const kCatalogTablePart2;

}  // namespace dsh::llm::detail
