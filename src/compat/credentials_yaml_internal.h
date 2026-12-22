#pragma once

#include <nlohmann/json.hpp>

#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace dsh::compat::cred_yaml {

std::string trim(std::string_view s);
std::string unquoteYamlScalar(std::string_view raw);
std::string quoteYamlDouble(std::string_view val);
std::string formatYamlRefKey(std::string_view ref);
bool isTopLevelSectionHeader(std::string_view t, std::string_view name);
size_t findYamlKeyColon(std::string_view trimmed);
std::optional<std::pair<std::string, std::string>> splitYamlKeyValue(std::string_view trimmed);
size_t findYamlEntryContinuationEnd(const std::vector<std::string>& lines,
                                    size_t start_next,
                                    size_t entry_indent);
std::vector<std::string> splitDocumentLines(std::string_view text);

// 消费原版 yaml@2.9.0 写出的多行折行标量与块标量
std::string consumeYamlScalarWithContinuations(const std::vector<std::string>& lines,
                                               size_t& idx,
                                               size_t parent_indent,
                                               std::string_view raw_tail,
                                               bool& out_was_quoted,
                                               bool allow_next_line_scalar = false);

// 从 .credentials.yaml 文本中解析单个 records.<key>（kind: grant）载荷
std::optional<nlohmann::json> parseGrantJsonRecordFromText(std::string_view text,
                                                           std::string_view key);

// api-key 记录（kind: api-key + key + 可选 env 映射）的渲染 / 解析 / 原位更新
struct ApiKeyRecordFields {
  std::optional<std::string> key;
  std::vector<std::pair<std::string, std::string>> env;
};
std::vector<std::string> renderApiKeyRecordBlock(std::string_view key, std::string_view secret,
                                                 size_t rec_indent = 2);
std::vector<std::string> renderApiKeyRecordBlockEx(std::string_view key, std::string_view secret,
                                                   const std::vector<std::pair<std::string, std::string>>& env,
                                                   size_t rec_indent = 2);
// secret 可缺省（上游 api-key 记录可以只有 env 或什么都不带，如 Bedrock 凭据链 / Vertex ADC）
std::vector<std::string> renderApiKeyRecordBlockFull(std::string_view key,
                                                     const std::optional<std::string>& secret,
                                                     const std::vector<std::pair<std::string, std::string>>& env,
                                                     size_t rec_indent = 2);
std::string patchApiKeyRecordFull(std::optional<std::string> existing,
                                  std::string_view key,
                                  bool present,
                                  std::optional<std::string_view> secret,
                                  const std::vector<std::pair<std::string, std::string>>& env,
                                  bool* out_modified = nullptr);
std::optional<std::string> parseApiKeyRecordFromText(std::string_view text, std::string_view key);
std::optional<ApiKeyRecordFields> parseApiKeyRecordFields(std::string_view text, std::string_view key);
std::string patchApiKeyRecord(std::optional<std::string> existing,
                              std::string_view key,
                              std::optional<std::string_view> secret,
                              bool* out_modified = nullptr);
std::string patchApiKeyRecordEx(std::optional<std::string> existing,
                                std::string_view key,
                                std::optional<std::string_view> secret,
                                const std::vector<std::pair<std::string, std::string>>& env,
                                bool* out_modified = nullptr);

// 保留原文件注释、refs 与其他记录，原位更新或删除 records.<key> 子树
std::string patchRecordsSection(std::optional<std::string> existing,
                                std::string_view key,
                                const nlohmann::json* next_payload,
                                bool* out_modified = nullptr);

}  // namespace dsh::compat::cred_yaml
