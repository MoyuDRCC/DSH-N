#pragma once

// 插件工作区（Installed 双栏）纯规则：搜索、分组顺序、选择回退与尺寸常量。
// 仅依赖标准库，供原生视图与 headless 测试共用。

#include "compat/session_search_text.h"

#include <algorithm>
#include <cstdint>
#include <cwctype>
#include <iterator>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace dsh::ui {

inline constexpr float kPluginWorkspaceHeaderHeight = 52.f;
inline constexpr float kPluginWorkspaceSidebarMinWidth = 228.f;
inline constexpr float kPluginWorkspaceSidebarMaxWidth = 320.f;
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
inline constexpr std::string_view kPluginWorkspaceThirdPartyTabPrefix = "tab:";
// 分组超过该条数时折叠，仅保留前 N 个槽位（被选中项可占末位槽位）
inline constexpr size_t kPluginWorkspaceCollapsedVisibleCount = 10;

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

// 分组固定顺序：已安装 → 内置 → 连接器 → 实验性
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

// 组合变音符区间（casefold 后保留的组合重音统一剥离，使 e/é 等互相命中）
inline bool pluginWorkspaceIsCombiningMark(uint32_t cp) noexcept {
  return (cp >= 0x0300u && cp <= 0x036Fu) || (cp >= 0x0483u && cp <= 0x0489u) ||
         (cp >= 0x0591u && cp <= 0x05BDu) || cp == 0x05BFu ||
         (cp >= 0x05C1u && cp <= 0x05C2u) || (cp >= 0x05C4u && cp <= 0x05C5u) || cp == 0x05C7u ||
         (cp >= 0x0610u && cp <= 0x061Au) || (cp >= 0x064Bu && cp <= 0x065Fu) || cp == 0x0670u ||
         (cp >= 0x06D6u && cp <= 0x06DCu) || (cp >= 0x06DFu && cp <= 0x06E4u) ||
         (cp >= 0x06E7u && cp <= 0x06E8u) || (cp >= 0x06EAu && cp <= 0x06EDu) ||
         (cp >= 0x1AB0u && cp <= 0x1AFFu) || (cp >= 0x1DC0u && cp <= 0x1DFFu) ||
         (cp >= 0x20D0u && cp <= 0x20FFu) || (cp >= 0xFE20u && cp <= 0xFE2Fu);
}

// NFKC 不会把 é/ñ/ö 等预组合拉丁字符拆成基字母+组合符，这里映射到基字母 ASCII 序列
inline std::string_view pluginWorkspaceLatinBaseLetters(uint32_t cp) noexcept {
  switch (cp) {
    case 0x00E0u: case 0x00E1u: case 0x00E2u: case 0x00E3u: case 0x00E4u: case 0x00E5u: return "a";
    case 0x00E6u: return "ae";
    case 0x00E7u: return "c";
    case 0x00E8u: case 0x00E9u: case 0x00EAu: case 0x00EBu: return "e";
    case 0x00ECu: case 0x00EDu: case 0x00EEu: case 0x00EFu: return "i";
    case 0x00F0u: return "d";
    case 0x00F1u: return "n";
    case 0x00F2u: case 0x00F3u: case 0x00F4u: case 0x00F5u: case 0x00F6u: case 0x00F8u: return "o";
    case 0x00F9u: case 0x00FAu: case 0x00FBu: case 0x00FCu: return "u";
    case 0x00FDu: case 0x00FFu: return "y";
    case 0x00FEu: return "th";
    case 0x0101u: case 0x0103u: case 0x0105u: return "a";
    case 0x0107u: case 0x0109u: case 0x010Bu: case 0x010Du: return "c";
    case 0x010Fu: case 0x0111u: return "d";
    case 0x0113u: case 0x0115u: case 0x0117u: case 0x0119u: case 0x011Bu: return "e";
    case 0x011Du: case 0x011Fu: case 0x0121u: case 0x0123u: return "g";
    case 0x0125u: case 0x0127u: return "h";
    case 0x0129u: case 0x012Bu: case 0x012Du: case 0x012Fu: case 0x0131u: return "i";
    case 0x0133u: return "ij";
    case 0x0135u: return "j";
    case 0x0137u: case 0x0138u: return "k";
    case 0x013Au: case 0x013Cu: case 0x013Eu: case 0x0140u: case 0x0142u: return "l";
    case 0x0144u: case 0x0146u: case 0x0148u: case 0x0149u: case 0x014Bu: return "n";
    case 0x014Du: case 0x014Fu: case 0x0151u: return "o";
    case 0x0153u: return "oe";
    case 0x0155u: case 0x0157u: case 0x0159u: return "r";
    case 0x015Bu: case 0x015Du: case 0x015Fu: case 0x0161u: return "s";
    case 0x0163u: case 0x0165u: case 0x0167u: return "t";
    case 0x0169u: case 0x016Bu: case 0x016Du: case 0x016Fu: case 0x0171u: case 0x0173u: return "u";
    case 0x0175u: return "w";
    case 0x0177u: return "y";
    case 0x017Au: case 0x017Cu: case 0x017Eu: return "z";
    default: return {};
  }
}

inline std::u16string pluginWorkspaceToUtf16(std::wstring_view text) {
  std::u16string out;
  out.reserve(text.size());
  for (wchar_t wc : text) {
    const uint32_t cp = static_cast<uint32_t>(wc);
    if (cp > 0xFFFFu) {
      const uint32_t v = cp - 0x10000u;
      out.push_back(static_cast<char16_t>(0xD800u + (v >> 10)));
      out.push_back(static_cast<char16_t>(0xDC00u + (v & 0x3FFu)));
    } else {
      out.push_back(static_cast<char16_t>(cp));
    }
  }
  return out;
}

// 搜索归一化：复用 sessionSearch 的 NFKC + 完整 Unicode casefold（只读），再做去变音符与空白折叠；原文显示不变
inline std::wstring pluginWorkspaceSearchFold(std::wstring_view text) {
  const std::u16string folded = compat::foldSessionSearchText(pluginWorkspaceToUtf16(text));
  std::wstring deaccented;
  deaccented.reserve(folded.size());
  for (size_t i = 0; i < folded.size();) {
    const uint16_t first = static_cast<uint16_t>(folded[i]);
    uint32_t cp = first;
    size_t units = 1;
    if (first >= 0xD800u && first <= 0xDBFFu && i + 1 < folded.size()) {
      const uint16_t second = static_cast<uint16_t>(folded[i + 1]);
      if (second >= 0xDC00u && second <= 0xDFFFu) {
        cp = 0x10000u + ((static_cast<uint32_t>(first) - 0xD800u) << 10) + (second - 0xDC00u);
        units = 2;
      }
    }
    if (pluginWorkspaceIsCombiningMark(cp)) {
      i += units;
      continue;
    }
    if (const std::string_view base = pluginWorkspaceLatinBaseLetters(cp); !base.empty()) {
      for (char c : base) deaccented.push_back(static_cast<wchar_t>(c));
    } else {
      for (size_t k = 0; k < units; ++k) deaccented.push_back(static_cast<wchar_t>(folded[i + k]));
    }
    i += units;
  }

  std::wstring out;
  out.reserve(deaccented.size());
  for (wchar_t ch : deaccented) {
    if (std::iswspace(ch)) {
      if (!out.empty() && out.back() != L' ') out.push_back(L' ');
      continue;
    }
    out.push_back(ch);
  }
  while (!out.empty() && out.back() == L' ') out.pop_back();
  return out;
}

inline bool pluginWorkspaceTokenChar(wchar_t ch) { return std::iswalnum(ch) != 0; }

// 无空格文字（中日韩）每个字符都视为词首；其余文字按分隔符之后起词首
inline bool pluginWorkspaceUnspacedChar(wchar_t ch) {
  const uint32_t cp = static_cast<uint32_t>(ch);
  return (cp >= 0x3040u && cp <= 0x30FFu) || (cp >= 0x3400u && cp <= 0x4DBFu) ||
         (cp >= 0x4E00u && cp <= 0x9FFFu) || (cp >= 0xAC00u && cp <= 0xD7AFu);
}

inline bool pluginWorkspaceWordStart(std::wstring_view text, size_t i) {
  if (i == 0) return true;
  if (pluginWorkspaceUnspacedChar(text[i])) return true;
  return !pluginWorkspaceTokenChar(text[i - 1]) && pluginWorkspaceTokenChar(text[i]);
}

// 单个关键词对折叠文本的评分：前缀 4、连续子串 3、词首起跳子序列 2+紧凑度；未命中返回 -1
inline double pluginWorkspaceKeyScore(std::wstring_view key, std::wstring_view term) {
  if (key.empty() || term.empty()) return -1.0;
  const size_t at = key.find(term);
  if (at == 0) return 4.0;
  if (at != std::wstring::npos) return 3.0;
  // 仅从词首起跳做贪心子序列匹配，使 mp 能命中 My Plugin 这类词首缩写；分数不超过 3，低于连续子串
  double best = -1.0;
  for (size_t start = 0; start < key.size(); ++start) {
    if (key[start] != term.front() || !pluginWorkspaceWordStart(key, start)) continue;
    size_t pos = start + 1;
    bool ok = true;
    for (size_t t = 1; t < term.size(); ++t) {
      while (pos < key.size() && key[pos] != term[t]) ++pos;
      if (pos >= key.size()) { ok = false; break; }
      ++pos;
    }
    if (!ok) continue;
    const double compact = static_cast<double>(term.size()) / static_cast<double>(pos - start);
    best = std::max(best, 2.0 + std::min(0.99, compact));
  }
  return best;
}

// 条目整句评分：每个词都须命中展示名、任一声明语言标题或包名，命中分数求和；空查询恒命中
inline double pluginWorkspaceEntryScore(const PluginWorkspaceEntry& entry, std::wstring_view query) {
  const std::wstring needle = pluginWorkspaceSearchFold(query);
  if (needle.empty()) return 0.0;
  double total = 0.0;
  size_t pos = 0;
  while (pos < needle.size()) {
    while (pos < needle.size() && needle[pos] == L' ') ++pos;
    if (pos >= needle.size()) break;
    size_t end = pos;
    while (end < needle.size() && needle[end] != L' ') ++end;
    const std::wstring_view token(needle.data() + pos, end - pos);
    double best = pluginWorkspaceKeyScore(pluginWorkspaceSearchFold(entry.label), token);
    for (const auto& title : entry.search_titles) {
      best = std::max(best, pluginWorkspaceKeyScore(pluginWorkspaceSearchFold(title), token));
    }
    if (best < 0.0) return -1.0;
    total += best;
    pos = end;
  }
  return total;
}

inline bool pluginWorkspaceEntryMatches(const PluginWorkspaceEntry& entry, std::wstring_view query) {
  return pluginWorkspaceEntryScore(entry, query) >= 0.0;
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
    // 命中条目按累计得分降序排列；同分保持 Host 清单顺序
    std::vector<std::pair<double, size_t>> ranked;
    for (size_t i = 0; i < group.entries.size(); ++i) {
      const double score = pluginWorkspaceEntryScore(group.entries[i], query);
      if (score >= 0.0) ranked.emplace_back(score, i);
    }
    std::stable_sort(ranked.begin(), ranked.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
    for (const auto& item : ranked) filtered.entries.push_back(group.entries[item.second]);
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

inline std::string resolvePluginWorkspaceTab(std::string_view stored, bool show_market_tab,
                                             const std::vector<std::string>& third_party_keys) {
  if (stored.starts_with(kPluginWorkspaceThirdPartyTabPrefix) &&
      std::find(third_party_keys.begin(), third_party_keys.end(), stored) != third_party_keys.end()) {
    return std::string(stored);
  }
  return resolvePluginWorkspaceTab(stored, show_market_tab);
}

inline std::string pluginWorkspaceThirdPartyTabId(std::string_view key) {
  return key.starts_with(kPluginWorkspaceThirdPartyTabPrefix)
      ? std::string(key.substr(kPluginWorkspaceThirdPartyTabPrefix.size())) : std::string{};
}

inline const std::vector<PluginWorkspaceEntry>& pluginWorkspaceVisibleGroupEntries(
    const PluginWorkspaceGroup& group, bool expanded, bool searching, std::string_view selected_key) {
  if (expanded || searching || group.entries.size() <= kPluginWorkspaceCollapsedVisibleCount) return group.entries;
  static thread_local std::vector<PluginWorkspaceEntry> visible;
  visible.clear();
  const size_t count = kPluginWorkspaceCollapsedVisibleCount;
  visible.insert(visible.end(), group.entries.begin(), group.entries.begin() + count);
  auto it = std::find_if(group.entries.begin() + count, group.entries.end(),
                         [&](const auto& e) { return e.key == selected_key; });
  if (it != group.entries.end() && std::find_if(visible.begin(), visible.end(),
      [&](const auto& e) { return e.key == selected_key; }) == visible.end()) visible.back() = *it;
  return visible;
}

inline bool pluginWorkspaceGroupToggleVisible(const PluginWorkspaceGroup& group, bool searching) {
  return !searching && group.entries.size() > kPluginWorkspaceCollapsedVisibleCount;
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

// 连接器分区内的逐条目详情选择键（官方连接器 connector:* 与自定义 MCP custom:*）
inline bool pluginWorkspaceSelectionIsConnectorDetail(std::string_view key) noexcept {
  return key.starts_with(kPluginWorkspaceSelectionConnectorPrefix) ||
         key.starts_with(kPluginWorkspaceSelectionCustomPrefix);
}

// Connectors 分区逐条详情标题旁的状态标签（纯枚举，视图层负责本地化与配色）
enum class ConnectorWorkspaceStatusTone : uint8_t {
  NotInstalled = 0,
  Enabled = 1,
  Disabled = 2,
  Unsupported = 3,
  Unrecognized = 4,
};

inline ConnectorWorkspaceStatusTone resolveConnectorWorkspaceStatus(
    bool is_custom, bool installed, bool enabled, bool supported, bool uneditable) noexcept {
  if (is_custom && uneditable) return ConnectorWorkspaceStatusTone::Unrecognized;
  if (!is_custom && (!supported || !installed)) {
    return !supported ? ConnectorWorkspaceStatusTone::Unsupported : ConnectorWorkspaceStatusTone::NotInstalled;
  }
  return enabled ? ConnectorWorkspaceStatusTone::Enabled : ConnectorWorkspaceStatusTone::Disabled;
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
