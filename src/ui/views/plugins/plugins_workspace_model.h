#pragma once

// 插件工作区（Installed 双栏）纯规则：搜索、分组顺序、选择回退与尺寸常量。
// 仅依赖标准库，供原生视图与 headless 测试共用。

#include <algorithm>
#include <cstdint>
#include <cwctype>
#include <iterator>
#include <string>
#include <string_view>
#include <vector>

namespace dsh::ui {

inline constexpr float kPluginWorkspaceHeaderHeight = 52.f;
inline constexpr float kPluginWorkspaceSidebarWidth = 226.f;
inline constexpr float kPluginWorkspaceContentMaxWidth = 960.f;
inline constexpr float kPluginWorkspaceDetailPaddingTop = 44.f;
inline constexpr float kPluginWorkspaceDetailPaddingX = 40.f;
inline constexpr float kPluginWorkspaceDetailPaddingBottom = 40.f;
inline constexpr float kPluginWorkspaceSearchHeight = 32.f;
inline constexpr float kPluginWorkspaceRowHeight = 34.f;
inline constexpr float kPluginWorkspaceRowIconBox = 24.f;
inline constexpr float kPluginWorkspaceWelcomeArtworkSize = 120.f;
inline constexpr float kPluginWorkspaceHeaderDividerThreshold = 0.5f;

inline constexpr std::string_view kPluginWorkspaceSelectionPackagePrefix = "pkg:";
inline constexpr std::string_view kPluginWorkspaceSelectionConnectorPrefix = "connector:";
inline constexpr std::string_view kPluginWorkspaceSelectionCustomPrefix = "custom:";
inline constexpr std::string_view kPluginWorkspaceConnectorsSectionKey = "section:connectors";

enum class PluginWorkspaceEntryKind : uint8_t {
  InstalledPackage = 0,
  BuiltinSetting = 1,
  Experimental = 2,
  OfficialConnector = 3,
  CustomServer = 4,
};

// 工作区左侧导航项（所有字段均是可搜索/可比较的数据，不携带插件运行时指针）
struct PluginWorkspaceEntry {
  std::string key;
  std::wstring label;
  std::vector<std::wstring> search_titles;
  std::string icon;
  bool enabled = true;
  PluginWorkspaceEntryKind kind = PluginWorkspaceEntryKind::InstalledPackage;
};

// 工作区导航分组：installed/builtin/connectors/experimental 固定顺序
struct PluginWorkspaceGroup {
  std::string id;
  std::wstring label;
  std::vector<PluginWorkspaceEntry> entries;
  bool has_more = false;
  bool has_connector_actions = false;
};

// 选择键构造/解析（key = 前缀 + 目标 id；Connectors 区块使用 section:connectors）
inline std::string pluginWorkspaceSelectionKey(std::string_view prefix, std::string_view id) {
  return std::string(prefix) + std::string(id);
}
inline std::string pluginWorkspacePackageSelectionKey(std::string_view id) {
  return pluginWorkspaceSelectionKey(kPluginWorkspaceSelectionPackagePrefix, id);
}
inline std::string pluginWorkspaceConnectorSelectionKey(std::string_view id) {
  return pluginWorkspaceSelectionKey(kPluginWorkspaceSelectionConnectorPrefix, id);
}
inline std::string pluginWorkspaceCustomSelectionKey(std::string_view id) {
  return pluginWorkspaceSelectionKey(kPluginWorkspaceSelectionCustomPrefix, id);
}
inline std::string pluginWorkspaceConnectorsSectionKey() {
  return std::string(kPluginWorkspaceConnectorsSectionKey);
}
inline bool pluginWorkspaceKeyHasPrefix(std::string_view key, std::string_view prefix) {
  return key.starts_with(prefix);
}
inline std::string pluginWorkspaceKeyTarget(std::string_view key, std::string_view prefix) {
  return key.starts_with(prefix) ? std::string(key.substr(prefix.size())) : std::string{};
}

// 分组固定顺序：已安装插件 → 内置插件配置 → 连接器 → 实验性插件
inline int pluginWorkspaceGroupRank(std::string_view id) noexcept {
  if (id == "installed") return 0;
  if (id == "builtin") return 1;
  if (id == "connectors") return 2;
  if (id == "experimental") return 3;
  return 100;
}

inline std::vector<PluginWorkspaceGroup> sortPluginWorkspaceGroups(std::vector<PluginWorkspaceGroup> groups) {
  std::stable_sort(groups.begin(), groups.end(), [](const PluginWorkspaceGroup& a, const PluginWorkspaceGroup& b) {
    return pluginWorkspaceGroupRank(a.id) < pluginWorkspaceGroupRank(b.id);
  });
  return groups;
}

// 折叠大小写与空白，供中英展示名、包名与声明语言标题的统一搜索使用
inline std::wstring pluginWorkspaceSearchFold(std::wstring_view text) {
  std::wstring out;
  out.reserve(text.size());
  for (wchar_t ch : text) {
    if (std::iswspace(ch)) {
      if (!out.empty() && out.back() != L' ') out.push_back(L' ');
      continue;
    }
    out.push_back(static_cast<wchar_t>(std::towlower(ch)));
  }
  while (!out.empty() && out.back() == L' ') out.pop_back();
  return out;
}

// 多词查询要求每个词都命中展示名、任一声明语言标题或包名；中文按子串命中
inline bool pluginWorkspaceEntryMatches(const PluginWorkspaceEntry& entry, std::wstring_view query) {
  const std::wstring needle = pluginWorkspaceSearchFold(query);
  if (needle.empty()) return true;
  size_t pos = 0;
  while (pos < needle.size()) {
    while (pos < needle.size() && needle[pos] == L' ') ++pos;
    if (pos >= needle.size()) break;
    size_t end = pos;
    while (end < needle.size() && needle[end] != L' ') ++end;
    const std::wstring_view token(needle.data() + pos, end - pos);
    bool hit = pluginWorkspaceSearchFold(entry.label).find(token) != std::wstring::npos;
    if (!hit) {
      for (const auto& title : entry.search_titles) {
        if (pluginWorkspaceSearchFold(title).find(token) != std::wstring::npos) {
          hit = true;
          break;
        }
      }
    }
    if (!hit) return false;
    pos = end;
  }
  return true;
}

inline std::vector<PluginWorkspaceGroup> filterPluginWorkspaceGroups(const std::vector<PluginWorkspaceGroup>& groups,
                                                                     std::wstring_view query) {
  if (pluginWorkspaceSearchFold(query).empty()) return groups;
  std::vector<PluginWorkspaceGroup> out;
  out.reserve(groups.size());
  for (const auto& group : groups) {
    PluginWorkspaceGroup filtered = group;
    filtered.entries.clear();
    filtered.has_more = false;
    for (const auto& entry : group.entries) {
      if (pluginWorkspaceEntryMatches(entry, query)) filtered.entries.push_back(entry);
    }
    if (!filtered.entries.empty()) out.push_back(std::move(filtered));
  }
  return out;
}

// 搜索无结果提示：查询非空且过滤后没有任何条目
inline bool pluginWorkspaceSearchEmpty(const std::vector<PluginWorkspaceGroup>& filtered_groups,
                                       std::wstring_view query) {
  return !pluginWorkspaceSearchFold(query).empty() && filtered_groups.empty();
}

// 标签页回退：连接器并入工作区后旧 connectors 标签与未知标签回退 installed；发现被禁用时同样回退
inline std::string resolvePluginWorkspaceTab(std::string_view stored, bool show_market_tab) {
  if (stored == "installed") return "installed";
  if (stored == "discover" && show_market_tab) return "discover";
  return "installed";
}

// 选择回退：选中条目被移除/不可用时清空并回到欢迎态；连接器区块仅在连接器可用时成立
inline std::string resolvePluginWorkspaceSelection(std::string_view stored,
                                                   const std::vector<std::string>& available_keys,
                                                   bool connectors_section_available) {
  if (stored.empty()) return {};
  if (stored == kPluginWorkspaceConnectorsSectionKey) {
    return connectors_section_available ? std::string(stored) : std::string{};
  }
  if (std::find(available_keys.begin(), available_keys.end(), stored) != available_keys.end()) {
    return std::string(stored);
  }
  return {};
}

inline bool pluginWorkspaceSelectionIsSection(std::string_view key) noexcept {
  return key == kPluginWorkspaceConnectorsSectionKey;
}

inline bool pluginWorkspaceWelcomeVisible(std::string_view selection_key) noexcept {
  return selection_key.empty();
}

inline bool pluginWorkspaceHeaderDividerVisible(float scroll_y) noexcept {
  return scroll_y > kPluginWorkspaceHeaderDividerThreshold;
}

// 内置插件/可选插件固定显示顺序（与插件管理页「更多」与旧列表保持一致）
inline int pluginBuiltinSettingRank(std::string_view id) noexcept {
  if (id == "subagent") return 0;
  if (id == "web-search") return 1;
  if (id == "agent-loop") return 2;
  if (id == "shell") return 3;
  if (id == "computer-use") return 4;
  if (id == "browser-use") return 5;
  return 100;
}

inline int pluginOptionalPluginRank(std::string_view id) noexcept {
  static constexpr std::string_view kOrder[] = {
      "voice-input", "read-aloud", "plugin-market", "auto-review", "forge", "connectors",
      "session-inspector", "timeline", "terminal-tools", "cot-translation", "session-search",
      "session-titles", "badge-skill", "session-auto-resume", "subagent-claude-code",
      "subagent-codex", "sidechat",
  };
  for (size_t i = 0; i < std::size(kOrder); ++i) {
    if (kOrder[i] == id) return static_cast<int>(i);
  }
  return 1000;
}

}  // namespace dsh::ui
