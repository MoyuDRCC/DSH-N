// 聊天侧选区索引（仅桌面 UI 线程）：
// - 普通 Text 座位（用户气泡/详情块）以 el::NodeRef 包裹盒记录可选中文本 rect 与来源元数据；
// - Markdown 座位通过 onSelectionChange 回传所属消息/Turn/源文与渲染选区；
// - 工具栏据此判断选区是否落在可引用块内，并统一解析成 Markdown 引用或纯文本。
#pragma once

#include "ui/model/quote_markdown.h"

#include <el/core/composer.h>

#include <algorithm>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace dsh::ui {

struct ChatTextSelectionSite {
  std::wstring site_id;
  QuoteSourceKind kind = QuoteSourceKind::Detail;
  std::wstring turn_key;
  std::wstring message_id;
  bool streaming = false;
  bool settled = true;
  el::NodeRef node{};
  std::wstring text;
};

struct ChatTextQuoteMeta {
  bool enabled = false;
  std::wstring site_id;
  QuoteSourceKind kind = QuoteSourceKind::Detail;
  std::wstring turn_key;
  std::wstring message_id;
  bool streaming = false;
  bool settled = true;
};

struct ChatMarkdownSelectionState {
  bool active = false;
  std::wstring site_key;
  QuoteSourceKind kind = QuoteSourceKind::AssistantProse;
  std::wstring turn_key;
  std::wstring message_id;
  bool streaming = false;
  bool settled = true;
  std::wstring raw_markdown;
  std::wstring selected_text;
  el::Rect bounds{};
};

struct ChatMarkdownSelectionSite {
  std::wstring key;
  QuoteSourceKind kind = QuoteSourceKind::AssistantProse;
  std::wstring turn_key;
  std::wstring message_id;
  bool streaming = false;
  bool settled = true;
  std::wstring raw_markdown;
};

struct ChatRuntimeQuoteCandidate {
  bool valid = false;
  bool has_settled_content = false;
  std::wstring markdown;
  el::Rect bounds{};
};

inline std::vector<ChatTextSelectionSite>& chatTextSelectionSites() {
  static std::vector<ChatTextSelectionSite> sites;
  return sites;
}

inline ChatMarkdownSelectionState& chatMarkdownSelectionState() {
  static ChatMarkdownSelectionState state;
  return state;
}

inline void registerChatTextSelectionSite(ChatTextQuoteMeta meta, el::NodeRef node, std::wstring_view text) {
  if (!meta.enabled || node.p == nullptr) return;
  auto& sites = chatTextSelectionSites();
  for (auto& s : sites) {
    if (s.site_id != meta.site_id) continue;
    s.kind = meta.kind;
    s.turn_key = std::move(meta.turn_key);
    s.message_id = std::move(meta.message_id);
    s.streaming = meta.streaming;
    s.settled = meta.settled;
    s.node = node;
    s.text.assign(text);
    return;
  }
  ChatTextSelectionSite s;
  s.site_id = std::move(meta.site_id);
  s.kind = meta.kind;
  s.turn_key = std::move(meta.turn_key);
  s.message_id = std::move(meta.message_id);
  s.streaming = meta.streaming;
  s.settled = meta.settled;
  s.node = node;
  s.text.assign(text);
  sites.push_back(std::move(s));
}

inline void setChatMarkdownSelection(const ChatMarkdownSelectionSite& site, std::wstring_view text, const el::Rect& bounds) {
  auto& state = chatMarkdownSelectionState();
  if (text.empty()) {
    if (state.active && state.site_key == site.key) state = ChatMarkdownSelectionState{};
    return;
  }
  state.active = true;
  state.site_key = site.key;
  state.kind = site.kind;
  state.turn_key = site.turn_key;
  state.message_id = site.message_id;
  state.streaming = site.streaming;
  state.settled = site.settled;
  state.raw_markdown = site.raw_markdown;
  state.selected_text.assign(text);
  state.bounds = bounds;
}

inline void clearChatMarkdownSelection() {
  chatMarkdownSelectionState() = ChatMarkdownSelectionState{};
}

template <class Ctrl>
inline std::function<void(std::wstring_view, el::Rect)> makeChatMarkdownSelectionHandler(
    const std::shared_ptr<Ctrl>& ctrl, ChatMarkdownSelectionSite site) {
  std::weak_ptr<Ctrl> weak = ctrl;
  return [weak, site = std::move(site)](std::wstring_view text, el::Rect bounds) {
    if (!text.empty()) el::clearTextSelection();  // Markdown 选区取代旧的普通文本选区
    setChatMarkdownSelection(site, text, bounds);
    if (auto c = weak.lock()) c->requestRecompose();
  };
}

namespace chat_selection_detail {

inline std::wstring trimText(std::wstring_view s) {
  size_t b = 0;
  size_t e = s.size();
  auto sp = [](wchar_t c) { return c == L' ' || c == L'\t' || c == L'\r' || c == L'\n'; };
  while (b < e && sp(s[b])) ++b;
  while (e > b && sp(s[e - 1])) --e;
  return std::wstring(s.substr(b, e - b));
}

inline bool intersects(const el::Rect& a, const el::Rect& b) {
  return a.x < b.x + b.w && a.x + a.w > b.x && a.y < b.y + b.h && a.y + a.h > b.y;
}

inline bool covers(const el::Rect& outer, const el::Rect& inner, float tolerance) {
  return inner.x >= outer.x - tolerance && inner.y >= outer.y - tolerance &&
         inner.x + inner.w <= outer.x + outer.w + tolerance && inner.y + inner.h <= outer.y + outer.h + tolerance;
}

}  // namespace chat_selection_detail

// 解析当前有效选区：全局 Text 选区优先于 Markdown 内部选区；跨用户气泡/跨块/Turn/流式/未落定返回 invalid。
inline ChatRuntimeQuoteCandidate resolveChatQuoteCandidate(const el::TextSelectionInfo& global_sel) {
  using namespace chat_selection_detail;
  ChatRuntimeQuoteCandidate out;
  if (global_sel.active) {
    // 新的全局 Text 选区覆盖旧的 Markdown 内部选区，避免选区清空后旧引用条残留。
    if (chatMarkdownSelectionState().active) chatMarkdownSelectionState() = ChatMarkdownSelectionState{};
    if (global_sel.selecting || global_sel.text.empty()) return out;
    struct Hit { const ChatTextSelectionSite* site; el::Rect rect; };
    std::vector<Hit> hits;
    auto& sites = chatTextSelectionSites();
    for (auto it = sites.begin(); it != sites.end();) {
      el::Rect rect{};
      if (!el::nodeWindowRect(it->node, &rect) || rect.w <= 0.f || rect.h <= 0.f) {
        it = sites.erase(it);
        continue;
      }
      if (intersects(rect, global_sel.bounds)) hits.push_back({&*it, rect});
      ++it;
    }
    if (hits.empty()) return out;
    for (const Hit& h : hits) {
      if (h.site->streaming || !h.site->settled) return out;
    }
    const std::wstring selected = trimText(global_sel.text);
    if (selected.empty()) return out;
    if (hits.size() == 1) {
      const ChatTextSelectionSite& site = *hits[0].site;
      if (!covers(hits[0].rect, global_sel.bounds, 10.f)) return out;
      if (site.text.find(selected) == std::wstring::npos) return out;
      QuoteSelectionSlice slice;
      slice.kind = site.kind;
      slice.turn_key = site.turn_key;
      slice.message_id = site.message_id;
      slice.selected_text = selected;
      slice.streaming = site.streaming;
      slice.settled = site.settled;
      QuoteSelectionResult res = resolveChatQuoteSelection({slice});
      if (!res.valid) return out;
      out.valid = true;
      out.has_settled_content = res.has_settled_content;
      out.markdown = std::move(res.markdown);
      out.bounds = global_sel.bounds;
      return out;
    }
    // 详情块跨多个 Text 节点：同一 Turn 内退化为纯文本；混入用户气泡/正文/流式块一律拒绝。
    std::sort(hits.begin(), hits.end(), [](const Hit& a, const Hit& b) {
      if (a.rect.y != b.rect.y) return a.rect.y < b.rect.y;
      return a.rect.x < b.rect.x;
    });
    std::wstring joined;
    el::Rect union_rect = hits[0].rect;
    const std::wstring turn = hits[0].site->turn_key;
    for (const Hit& h : hits) {
      if (h.site->kind != QuoteSourceKind::Detail || h.site->turn_key != turn) return out;
      const float right = std::max(union_rect.x + union_rect.w, h.rect.x + h.rect.w);
      const float bottom = std::max(union_rect.y + union_rect.h, h.rect.y + h.rect.h);
      union_rect.x = std::min(union_rect.x, h.rect.x);
      union_rect.y = std::min(union_rect.y, h.rect.y);
      union_rect.w = right - union_rect.x;
      union_rect.h = bottom - union_rect.y;
      const std::wstring piece = trimText(h.site->text);
      if (piece.empty()) continue;
      if (!joined.empty()) joined.push_back(L'\n');
      joined += piece;
    }
    if (!covers(union_rect, global_sel.bounds, 10.f)) return out;
    if (joined.find(selected) == std::wstring::npos) return out;
    QuoteSelectionSlice slice;
    slice.kind = QuoteSourceKind::Detail;
    slice.turn_key = turn;
    slice.selected_text = global_sel.text;
    slice.settled = true;
    QuoteSelectionResult res = resolveChatQuoteSelection({slice});
    if (!res.valid) return out;
    out.valid = true;
    out.has_settled_content = res.has_settled_content;
    out.markdown = std::move(res.markdown);
    out.bounds = global_sel.bounds;
    return out;
  }

  const ChatMarkdownSelectionState& state = chatMarkdownSelectionState();
  if (!state.active || state.streaming || !state.settled) return out;
  QuoteSelectionSlice slice;
  slice.kind = state.kind;
  slice.turn_key = state.turn_key;
  slice.message_id = state.message_id;
  slice.raw_markdown = state.raw_markdown;
  slice.selected_text = state.selected_text;
  slice.streaming = state.streaming;
  slice.settled = state.settled;
  QuoteSelectionResult res = resolveChatQuoteSelection({slice});
  if (!res.valid) return out;
  out.valid = true;
  out.has_settled_content = res.has_settled_content;
  out.markdown = std::move(res.markdown);
  out.bounds = state.bounds;
  return out;
}

}  // namespace dsh::ui
