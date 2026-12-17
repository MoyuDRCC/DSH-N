#pragma once

#include "base/utf.h"
#include "el/gfx/svg_doc.h"
#include "el/ui.h"
#include "plugin/services/ui_contribution_store.h"
#include "ui/theme/dsh_icons.h"
#include "ui/theme/dsh_theme.h"
#include "ui/widgets/view_common.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace dsh::ui {

// 原版对齐的 12 色分类高对比度色板（相邻色相差大，同屏自动去重）
inline constexpr std::array<uint32_t, 12> kPluginCategoryPaletteRgb = {
    0xEB5757u, 0x2D9CDBu, 0xF2994Au, 0x27AE60u,
    0x9B51E0u, 0xD4A72Cu, 0x16A085u, 0xE2688Cu,
    0x4E7CF6u, 0xA0764Au, 0xBB6BD9u, 0x5B8DEFu,
};

inline constexpr uint32_t kPluginUnassignedRgb = 0x8A9099u;

inline constexpr std::array<std::string_view, 12> kPluginCategoryPaletteHex = {
    "#EB5757", "#2D9CDB", "#F2994A", "#27AE60",
    "#9B51E0", "#D4A72C", "#16A085", "#E2688C",
    "#4E7CF6", "#A0764A", "#BB6BD9", "#5B8DEF",
};

inline constexpr std::array<std::string_view, 8> kPluginSemanticIcons = {
    "grid", "folder", "puzzle", "terminal", "branch", "star", "box", "briefcase",
};

inline el::Color parseHexColorOr(std::string_view hex, el::Color fallback) noexcept {
  if (hex.size() != 7 || hex[0] != '#') return fallback;
  auto hexNib = [](char c) -> int {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
    if (c >= 'A' && c <= 'F') return 10 + (c - 'A');
    return -1;
  };
  const int r1 = hexNib(hex[1]), r2 = hexNib(hex[2]);
  const int g1 = hexNib(hex[3]), g2 = hexNib(hex[4]);
  const int b1 = hexNib(hex[5]), b2 = hexNib(hex[6]);
  if (r1 < 0 || r2 < 0 || g1 < 0 || g2 < 0 || b1 < 0 || b2 < 0) return fallback;
  const uint32_t rgb = (static_cast<uint32_t>((r1 << 4) | r2) << 16) |
                       (static_cast<uint32_t>((g1 << 4) | g2) << 8) |
                       static_cast<uint32_t>((b1 << 4) | b2);
  return el::Color(0xFF000000u | rgb);
}

inline constexpr uint32_t fnv1a32Str(std::string_view s) noexcept {
  uint32_t h = 2166136261u;
  for (unsigned char c : s) {
    h ^= static_cast<uint32_t>(c);
    h *= 16777619u;
  }
  return h;
}

// 统一 64 位 FNV-1a 哈希，供 UI 槽位与列表稳定 Key 生成复用
inline constexpr uint64_t fnv1a64Str(std::string_view s, uint64_t seed = 14695981039346656037ULL) noexcept {
  uint64_t h = seed;
  for (unsigned char c : s) {
    h ^= static_cast<uint64_t>(c);
    h *= 1099511628211ULL;
  }
  return h;
}

inline constexpr uint64_t fnv1a64Pair(std::string_view a,
                                      std::string_view b,
                                      uint64_t seed = 14695981039346656037ULL) noexcept {
  uint64_t h = fnv1a64Str(a, seed);
  h ^= 0x3Au;
  h *= 1099511628211ULL;
  return fnv1a64Str(b, h);
}

// 为一组侧栏分组计算最终展示色：优先尊重显式 color，空色按 id 做 FNV-1a 同屏去重分配
inline std::unordered_map<std::string, el::Color> resolveGroupColorMap(
    const std::vector<plugin::SidebarGroupItem>& groups) {
  std::unordered_set<uint32_t> used;
  std::unordered_map<std::string, el::Color> out;
  out.reserve(groups.size());
  for (const auto& g : groups) {
    if (!g.color.empty()) {
      const el::Color c = parseHexColorOr(g.color, el::Color(0xFF000000u | kPluginUnassignedRgb));
      used.insert(c.argb & 0x00FFFFFFu);
      out[g.id] = c;
    }
  }
  for (const auto& g : groups) {
    if (out.contains(g.id)) continue;
    const size_t base = fnv1a32Str(g.id) % kPluginCategoryPaletteRgb.size();
    uint32_t picked = kPluginCategoryPaletteRgb[base];
    for (size_t step = 0; step < kPluginCategoryPaletteRgb.size(); ++step) {
      const uint32_t cand = kPluginCategoryPaletteRgb[(base + step) % kPluginCategoryPaletteRgb.size()];
      if (!used.contains(cand)) {
        picked = cand;
        break;
      }
    }
    used.insert(picked);
    out[g.id] = el::Color(0xFF000000u | picked);
  }
  return out;
}

inline std::string_view semanticIconSvgXml(std::string_view name) noexcept {
  if (name.empty() || name == "grid" || name == "category") {
    return R"(<svg viewBox="0 0 16 16" fill="currentColor"><rect x="2.2" y="2.2" width="4.8" height="4.8" rx="1.2"/><rect x="9" y="2.2" width="4.8" height="4.8" rx="1.2"/><rect x="2.2" y="9" width="4.8" height="4.8" rx="1.2"/><rect x="9" y="9" width="4.8" height="4.8" rx="1.2"/></svg>)";
  }
  if (name == "star") {
    return R"(<svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="2" stroke-linecap="round" stroke-linejoin="round"><polygon points="12 2 15.09 8.26 22 9.27 17 14.14 18.18 21.02 12 17.77 5.82 21.02 7 14.14 2 9.27 8.91 8.26 12 2"/></svg>)";
  }
  if (name == "branch") {
    return R"(<svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="2" stroke-linecap="round" stroke-linejoin="round"><line x1="6" y1="3" x2="6" y2="15"/><circle cx="18" cy="6" r="3"/><circle cx="6" cy="18" r="3"/><path d="M18 9a9 9 0 0 1-9 9"/></svg>)";
  }
  if (name == "box") {
    return R"(<svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="2" stroke-linecap="round" stroke-linejoin="round"><path d="M21 8a2 2 0 0 0-1-1.73l-7-4a2 2 0 0 0-2 0l-7 4A2 2 0 0 0 3 8v8a2 2 0 0 0 1 1.73l7 4a2 2 0 0 0 2 0l7-4A2 2 0 0 0 21 16Z"/><path d="m3.3 7 8.7 5 8.7-5"/><path d="M12 22V12"/></svg>)";
  }
  if (name == "briefcase") {
    return R"(<svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="2" stroke-linecap="round" stroke-linejoin="round"><rect x="2" y="7" width="20" height="14" rx="2"/><path d="M16 21V5a2 2 0 0 0-2-2h-4a2 2 0 0 0-2 2v16"/></svg>)";
  }
  if (name == "tag") {
    return R"(<svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="2" stroke-linecap="round" stroke-linejoin="round"><path d="M12 2H2v10l9.29 9.29c.94.94 2.48.94 3.42 0l6.58-6.58c.94-.94.94-2.48 0-3.42L12 2Z"/><path d="M7 7h.01"/></svg>)";
  }
  if (name == "bookmark") {
    return R"(<svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="2" stroke-linecap="round" stroke-linejoin="round"><path d="m19 21-7-4-7 4V5a2 2 0 0 1 2-2h10a2 2 0 0 1 2 2v16z"/></svg>)";
  }
  if (name == "globe") {
    return R"(<svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="2" stroke-linecap="round" stroke-linejoin="round"><circle cx="12" cy="12" r="10"/><path d="M12 2a14.5 14.5 0 0 0 0 20 14.5 14.5 0 0 0 0-20"/><path d="M2 12h20"/></svg>)";
  }
  if (name == "code") {
    return R"(<svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="2" stroke-linecap="round" stroke-linejoin="round"><polyline points="16 18 22 12 16 6"/><polyline points="8 6 2 12 8 18"/></svg>)";
  }
  if (name == "check" || name == "check-circle") {
    return R"(<svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="2" stroke-linecap="round" stroke-linejoin="round"><path d="M22 11.08V12a10 10 0 1 1-5.93-9.14"/><polyline points="22 4 12 14.01 9 11.01"/></svg>)";
  }
  if (name == "bolt" || name == "zap") {
    return R"(<svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="2" stroke-linecap="round" stroke-linejoin="round"><polygon points="13 2 3 14 12 14 11 22 21 10 12 10 13 2"/></svg>)";
  }
  if (name == "list" || name == "tasks") {
    return R"(<svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="2" stroke-linecap="round" stroke-linejoin="round"><line x1="8" y1="6" x2="21" y2="6"/><line x1="8" y1="12" x2="21" y2="12"/><line x1="8" y1="18" x2="21" y2="18"/><line x1="3" y1="6" x2="3.01" y2="6"/><line x1="3" y1="12" x2="3.01" y2="12"/><line x1="3" y1="18" x2="3.01" y2="18"/></svg>)";
  }
  if (name == "clock") {
    return R"(<svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="2" stroke-linecap="round" stroke-linejoin="round"><circle cx="12" cy="12" r="10"/><polyline points="12 6 12 12 16 14"/></svg>)";
  }
  if (name == "layers") {
    return R"(<svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="2" stroke-linecap="round" stroke-linejoin="round"><polygon points="12 2 2 7 12 12 22 7 12 2"/><polyline points="2 17 12 22 22 17"/><polyline points="2 12 12 17 22 12"/></svg>)";
  }
  return {};
}

// 统一渲染插件语义图标（支持内置 DshIcon、扩展语义 SVG 与 <=4KB 缓存内联 SVG）
inline void renderPluginSemanticIcon(std::string_view icon_spec, float size, el::Color color) {
  if (icon_spec == "folder") {
    renderDshIcon(DshIcon::FolderClosed, size, color);
    return;
  }
  if (icon_spec == "puzzle") {
    renderDshIcon(DshIcon::Puzzle, size, color);
    return;
  }
  if (icon_spec == "terminal") {
    renderDshIcon(DshIcon::TerminalPrompt, size, color);
    return;
  }
  if (icon_spec == "sparkles" || icon_spec == "sparkle") {
    renderDshIcon(DshIcon::Sparkle, size, color);
    return;
  }
  if (icon_spec == "pin") {
    renderDshIcon(DshIcon::PinOutline, size, color);
    return;
  }
  if (icon_spec == "plus") {
    renderDshIcon(DshIcon::PlusThin, size, color);
    return;
  }
  if (icon_spec == "edit") {
    renderDshIcon(DshIcon::EditPen, size, color);
    return;
  }
  if (icon_spec == "trash") {
    renderDshIcon(DshIcon::Trash, size, color);
    return;
  }
  if (icon_spec == "sliders") {
    renderDshIcon(DshIcon::SlidersFilter, size, color);
    return;
  }

  std::string_view svg_xml = icon_spec;
  if (!svg_xml.starts_with("<svg") && !svg_xml.starts_with("<?xml")) {
    svg_xml = semanticIconSvgXml(icon_spec);
    if (svg_xml.empty()) svg_xml = semanticIconSvgXml("grid");
  }
  if (svg_xml.size() > plugin::UiContributionStore::kMaxInlineSvgBytes) {
    svg_xml = semanticIconSvgXml("grid");
  }

  std::string xml_key(svg_xml);
  el::ui::PaintBoxProps pb;
  pb.paint = [xml_key = std::move(xml_key), color](el::Canvas& cv, const el::Rect& r) {
    static std::mutex cache_mu;
    static std::unordered_map<std::string, std::shared_ptr<el::SvgDocument>> cache;
    std::shared_ptr<el::SvgDocument> doc;
    {
      std::scoped_lock lk(cache_mu);
      auto it = cache.find(xml_key);
      if (it != cache.end()) {
        doc = it->second;
      } else {
        if (cache.size() >= 128) cache.clear();
        auto parsed = std::make_shared<el::SvgDocument>();
        if (el::SvgDocument::parse(xml_key, parsed.get())) {
          cache.emplace(xml_key, parsed);
          doc = std::move(parsed);
        }
      }
    }
    if (doc) doc->paint(cv, r, color, true);
  };
  el::ui::PaintBox(pb, el::Mod().fixedWidth(size).fixedHeight(size));
}

// 双语对称回退选取：优先当前语言，缺失时回退另一语言
inline constexpr std::string_view pickLocalizedPluginText(bool is_en,
                                                          std::string_view zh,
                                                          std::string_view en) noexcept {
  if (is_en) return !en.empty() ? en : zh;
  return !zh.empty() ? zh : en;
}

// 统一渲染外部插件注册的工作区标记（workspace.mark）：
// Key 仅绑定 plugin_id 与槽位序号，避免动态 badge/icon 更新导致 Tooltip 卸载闪烁
inline void renderWorkspaceMarks(const std::vector<plugin::WorkspaceMarkItem>& marks,
                                 const DshPalette& pal,
                                 bool is_en,
                                 uint64_t key_seed,
                                 float icon_size,
                                 el::Placement tip_placement) {
  for (size_t mi = 0; mi < marks.size(); ++mi) {
    const auto& mk = marks[mi];
    const uint64_t mkey = fnv1a64Str(mk.plugin_id, key_seed ^ static_cast<uint64_t>(mi));
    el::ui::Key(mkey, [&]() {
      const el::Color col = mk.color.empty()
                                ? pal.text_tertiary
                                : parseHexColorOr(mk.color, pal.text_tertiary);
      const std::wstring tip = utf::utf8ToWide(pickLocalizedPluginText(is_en, mk.tooltip_zh, mk.tooltip_en));
      auto drawMark = [&]() {
        el::ui::Row(el::Mod().gapSize(3.f).alignItems(el::Align::Center), [&]() {
          if (!mk.icon.empty()) renderPluginSemanticIcon(mk.icon, icon_size, col);
          if (!mk.badge.empty()) {
            const std::wstring bw = utf::utf8ToWide(mk.badge);
            el::FontSpec bf = el::Tok::font(el::Tk::kFontBase);
            bf.size = 11.f;
            bf.weight = 500;
            bf.lineHeight = 16.f;
            el::ui::PaintBoxProps bpb;
            bpb.measure = [bw, bf](const el::Constraints&) -> el::Size {
              const float tw = std::min(72.f, std::ceil(el::measureText(bw, bf, el::kInfinity, false).w));
              return {tw, 16.f};
            };
            bpb.paint = [bw, bf, fg = mk.color.empty() ? pal.text_secondary : col](
                            el::Canvas& cv, const el::Rect& r) {
              el::paintText(cv, bw, bf, r, fg, el::Align::Start, false, true);
            };
            el::ui::PaintBox(bpb);
          }
        });
      };
      renderDshTooltip(tip, tip_placement, drawMark, {}, 500, tip.empty());
    });
  }
}

}  // namespace dsh::ui
