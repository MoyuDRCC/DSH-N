#pragma once

#include "ui/model/view_types.h"

#include <cstddef>
#include <string_view>
#include <vector>

namespace dsh::ui {

constexpr size_t kSidebarSearchResultLimit = 50;

// 侧栏搜索单条命中项（本地元数据层级命中或异步全文 provider 命中）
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

// 归一化搜索宽字符串（供搜索输入清理等既有调用方复用）
std::wstring normalizeSearchTextWide(std::wstring_view sv);

// 空白分词并归一化
std::vector<std::wstring> tokenizeSearchQueryWide(std::wstring_view query);

// 按上游 tree.ts local tier 规则排序：
// 1) TextSearchIndex 全词 AND 召回（fuzzy title/label 4/3/2+bonus，substring id 1）后分 literal(phrases→words)/partial/fuzzy；
// 2) 合并顺序为 local literal → 远程 provider 序命中 → local partial → local fuzzy，按会话 id 去重并截断 limit；
// 3) hasMore = remote_has_more || 去重后候选数 > limit。
SidebarSearchResultSet rankSidebarSearchMatches(
    const std::vector<SessionListRow>& sessions,
    std::wstring_view query,
    SessionFilterMode filter_mode,
    bool remote_has_more,
    size_t limit = kSidebarSearchResultLimit);

}  // namespace dsh::ui
