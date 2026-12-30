#pragma once

#include "compat/credentials.h"

#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace dsh::compat::cred_doc {

// 按本版本读取规则检验凭据文档：返回 nullopt 表示可读取，否则给出不含原文的分类原因。
std::optional<CredentialsDocumentIssue> classifyDocument(std::string_view text);

// 按当前平台命令行引号规则切分参数，保留各参数原样拼写（供重启时原样回写）。
std::vector<std::wstring> splitCommandLine(std::wstring_view command_line);

}  // namespace dsh::compat::cred_doc
