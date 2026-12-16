#pragma once

#include "ui/model/view_types.h"

#include <cstddef>
#include <string_view>
#include <vector>

namespace dsh::ui {

constexpr size_t kSidebarSearchResultLimit = 50;

// 侧栏搜索单条命中项（本地 4 档模糊评分或异步全文摘要命中）
struct SidebarSearchHit {
  size_t session_index = 0;
  double score = 0.0;
  bool from_local = false;
};

// 侧栏搜索去重合并并截断后的结果集
struct SidebarSearchResultSet {
  std::vector<SidebarSearchHit> items;
  bool has_more = false;
};

// 归一化搜索宽字符串（Unicode 大小写折叠 + 全角转半角，跨本地模糊与全文检索共享）
std::wstring normalizeSearchTextWide(std::wstring_view sv);

// 空白分词并归一化，用于多词 AND 匹配
std::vector<std::wstring> tokenizeSearchQueryWide(std::wstring_view query);

// 按多词 AND 语义执行 4 档本地评分（前缀 > 子串 > 词首模糊 > Session ID 子串），
// 去重合并异步全文检索命中并按 limit 截断。
SidebarSearchResultSet rankSidebarSearchMatches(
    const std::vector<SessionListRow>& sessions,
    std::wstring_view query,
    SessionFilterMode filter_mode,
    bool remote_has_more,
    size_t limit = kSidebarSearchResultLimit);

}  // namespace dsh::ui
