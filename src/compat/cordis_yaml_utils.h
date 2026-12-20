#pragma once

#include "base/result.h"

#include <nlohmann/json.hpp>

#include <string>
#include <string_view>
#include <vector>

namespace dsh::compat::yaml {

// 按 rc.4 Include 方言解析一份 loader patch 列表（顶层 YAML 数组或等价 JSON）：
// - 块/流式映射与序列、引号标量、块标量、注释与 UTF-8 BOM；
// - `!!js` 标量保留为 {"__jsExpr": "<源码>"}（与 rc.4 运行时同一标记对象，本机不执行）；
// - entry_lines 给出顶层每个 patch 条目的起始行号（1 起），用于诊断定位。
struct EntryYamlDocument {
  nlohmann::ordered_json value = nlohmann::ordered_json::array();
  std::vector<int> entry_lines;
};
Result<EntryYamlDocument> parseEntryYamlDocument(std::string_view content);

struct SyncKv {
  std::string key;
  std::string value;
  bool is_default = false;
  bool raw_literal = false;
  bool remove_when_default = false;  // true 时若 is_default 或 value 为空则删除已有键并按需清理空段
};

struct SyncSection {
  std::string id;
  std::string package_name;
  std::vector<SyncKv> entries;
};

std::string trim(std::string_view s);
int leadingSpaces(std::string_view line) noexcept;
std::string indentStr(int n);

// 解析 YAML 标量（还原双引号转义、单引号双写并剥离行尾注释）与按引号外冒号拆分键值
std::string unquote(std::string_view raw);
bool splitKeyValue(std::string_view trimmed, std::string& out_key, std::string& out_val);

// 编码为原版 js-yaml 严格可解析的 YAML 标量 / 键名
std::string formatScalar(std::string_view val, bool raw_literal = false);
std::string formatKey(std::string_view key);
std::string formatDoubleClean(double v);

// 批量调整 YAML 片段的统一前导缩进偏移
void reindentAppend(std::vector<std::string>& dst, const std::vector<std::string>& src, int delta);

// 移除顶层空序列占位行 "[]"（含行尾注释），防止追加 "- id:" 产生非法 YAML
void stripTopLevelEmptySequence(std::vector<std::string>& lines);

// 在顶层 YAML 数组项中定位 `- id: <target_id>` 的行区间 [out_start, out_end)
bool findSectionRange(const std::vector<std::string>& lines,
                      std::string_view target_id,
                      size_t& out_start,
                      size_t& out_end);

// 原位更新单个 section.config 下的标量键值（保留注释与其他子块）
bool patchSectionInPlace(std::vector<std::string>& lines, const SyncSection& sec);

// 原位替换或删除单个 section.config 下的命名子块（replacement_at_indent4 为空则删除该子块）
bool patchConfigSubBlock(std::vector<std::string>& lines,
                         std::string_view section_id,
                         std::string_view package_name,
                         std::string_view key,
                         const std::vector<std::string>& replacement_at_indent4);

// 原位设置或移除 section 顶层的 `disabled: true`
bool patchSectionDisabled(std::vector<std::string>& lines,
                          std::string_view section_id,
                          std::string_view package_name,
                          bool disabled);

}  // namespace dsh::compat::yaml
