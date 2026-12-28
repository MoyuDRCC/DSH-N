#pragma once

#include "base/time_utils.h"
#include "ui/model/process_grouper.h"
#include "ui/model/secret_text_masker.h"
#include "ui/model/tool_card_projector.h"
#include "ui/theme/dsh_icons.h"
#include "ui/theme/motion_primitives.h"
#include "ui/views/chat/action_card_view.h"
#include "ui/views/chat/chat_context_view.h"
#include "ui/views/chat/chat_selection_index.h"
#include "ui/views/chat/chat_user_image.h"
#include "ui/views/chat/hero_whale_view.h"
#include "ui/widgets/view_common.h"

#include <algorithm>
#include <cwchar>
#include <cwctype>
#include <filesystem>
#include <string>

namespace dsh::ui {
namespace {

constexpr uint64_t fnv1a64(std::string_view s) noexcept {
  uint64_t h = 14695981039346656037ULL;
  for (unsigned char c : s) {
    h ^= static_cast<uint64_t>(c);
    h *= 1099511628211ULL;
  }
  return h;
}

// 渲染 15 类活动主导图标
void renderProcessActivityIcon(uint8_t cat_raw, float size, el::Color color) {
  switch (static_cast<ProcessActivityCategory>(cat_raw)) {
    case ProcessActivityCategory::Thinking:  renderDshIcon(DshIcon::ThinkBulb, size, color); return;
    case ProcessActivityCategory::Read:
    case ProcessActivityCategory::ReadImage:
    case ProcessActivityCategory::WebFetch:  renderDshIcon(DshIcon::BrowseDoc, size, color); return;
    case ProcessActivityCategory::Search:    renderDshIcon(DshIcon::Search, size, color); return;
    case ProcessActivityCategory::Write:
    case ProcessActivityCategory::Edit:      renderDshIcon(DshIcon::EditPen, size, color); return;
    case ProcessActivityCategory::Commands:  renderDshIcon(DshIcon::TerminalPrompt, size, color); return;
    case ProcessActivityCategory::Code:      renderDshIcon(DshIcon::CodeHash, size, color); return;
    case ProcessActivityCategory::WebSearch: renderDshIcon(DshIcon::GlobeBrowser, size, color); return;
    case ProcessActivityCategory::Subagents: renderDshIcon(DshIcon::BotPreset, size, color); return;
    case ProcessActivityCategory::Plan:      renderDshIcon(DshIcon::PlanOutline, size, color); return;
    case ProcessActivityCategory::Questions: renderDshIcon(DshIcon::HelpCircle, size, color); return;
    case ProcessActivityCategory::Context:   renderDshIcon(DshIcon::ContextInjection, size, color); return;
    case ProcessActivityCategory::Tools:     renderDshIcon(DshIcon::Sparkle, size, color); return;
  }
  renderDshIcon(DshIcon::Sparkle, size, color);
}

// 渲染整轮耗时标题：数字段切换等宽字体以获得等宽数字对齐
void renderTurnProcessLabel(std::wstring_view title, float font_size, el::TokenId color_tok) {
  const float line_h = 24.f + (font_size - 14.f);
  el::ui::Row(el::Mod().alignItems(el::Align::Center).clipContent(), [&]() {
    size_t pos = 0;
    while (pos < title.size()) {
      const bool is_digit = (title[pos] >= L'0' && title[pos] <= L'9');
      size_t end = pos + 1;
      while (end < title.size() && ((title[end] >= L'0' && title[end] <= L'9') == is_digit)) {
        ++end;
      }
      const el::TokenId ftok = is_digit ? el::Tk::kFontMono : el::Tk::kFontBase;
      el::FontSpec f = el::Tok::font(ftok);
      f.size = font_size;
      f.weight = 400;
      f.lineHeight = line_h;
      el::ui::TextProps tp{title.substr(pos, end - pos), ftok, color_tok};
      tp.fontSpec = &f;
      tp.maxLines = 1;
      tp.ellipsis = true;
      el::ui::Text(tp);
      pos = end;
    }
  });
}

// 零分配剥离模型思维链前置的 <signature>...</signature> 元数据块及前导空白
std::wstring_view trimLeadingReasoningSignature(std::wstring_view raw) noexcept {
  size_t b = 0;
  while (b < raw.size()) {
    while (b < raw.size() && std::iswspace(raw[b])) ++b;
    if (b + 11 <= raw.size() && raw.substr(b, 11) == L"<signature>") {
      const size_t close = raw.find(L"</signature>", b + 11);
      if (close == std::wstring_view::npos) return {};
      b = close + 12;
      continue;
    }
    break;
  }
  while (b < raw.size() && std::iswspace(raw[b])) ++b;
  return raw.substr(b);
}

std::wstring stripReasoningSignature(std::wstring_view raw) {
  return std::wstring(trimLeadingReasoningSignature(raw));
}

bool hasVisibleReasoningText(std::wstring_view raw) noexcept {
  return !trimLeadingReasoningSignature(raw).empty();
}

// 检查当前轮次列表末尾是否存在未隐藏的运行中 ProcessGroup（供外层间距与尾部行共用）
bool hasLiveProcessGroupInActiveTurn(const AppController& ctrl) noexcept {
  const auto& all_items = ctrl.activeItems();
  for (auto it = all_items.rbegin(); it != all_items.rend(); ++it) {
    if (it->kind == ChatDisplayItem::Kind::User) break;
    if (it->kind == ChatDisplayItem::Kind::ProcessGroup && it->group_live && !it->group_header_hidden) {
      return true;
    }
  }
  return false;
}

bool hasNonWhitespace(std::wstring_view text) noexcept {
  for (wchar_t ch : text) {
    if (!std::iswspace(ch)) return true;
  }
  return false;
}

// 零分配快路径判定流式正文在剥离 ActionCard 围栏后是否存在可见内容（与 renderStreamingTailRow 完全一致）
bool hasVisibleStreamText(const std::wstring& raw) {
  if (raw.empty()) return false;
  if (raw.find(L"```") == std::wstring::npos && raw.find(L"~~~") == std::wstring::npos) {
    return hasNonWhitespace(raw);
  }
  return hasNonWhitespace(stripActionCardFencesForDisplay(raw, true));
}

// 规范化单段预览：剥离 ** 标记、折叠所有空白为单空格、按 UTF-16 安全边界截断至 160 字符并附省略号
std::wstring normalizePreviewParagraph(std::wstring_view para, size_t cap = 160u) {
  std::wstring out;
  out.reserve(std::min<size_t>(para.size(), cap + 2u));
  bool prev_space = true;
  bool truncated = false;
  size_t i = 0;
  while (i < para.size()) {
    if (para[i] == L'*' && (i + 1) < para.size() && para[i + 1] == L'*') {
      i += 2;
      continue;
    }
    const wchar_t ch = para[i];
    if (std::iswspace(ch)) {
      if (!prev_space) {
        if (out.size() + 1 >= cap) {
          truncated = true;
          break;
        }
        out.push_back(L' ');
      }
      prev_space = true;
      ++i;
      continue;
    }
    prev_space = false;
    const bool is_high_surr = (ch >= 0xD800 && ch <= 0xDBFF && (i + 1) < para.size());
    const size_t step = is_high_surr ? 2u : 1u;
    if (out.size() + step >= cap) {
      truncated = true;
      break;
    }
    out.append(para.substr(i, step));
    i += step;
  }
  while (!out.empty() && out.back() == L' ') out.pop_back();
  if (truncated && !out.empty()) out.push_back(L'…');
  return out;
}

// 提取流式思考最新非空段落预览（\r?\n[\t ]*\r?\n 分段，折叠换行并 160 字省略截断）
std::wstring extractLatestReasoningPreview(std::wstring_view sr_raw) {
  const std::wstring_view sr = trimLeadingReasoningSignature(sr_raw);
  if (sr.empty()) return {};
  size_t para_end = sr.size();
  while (para_end > 0) {
    while (para_end > 0 && std::iswspace(sr[para_end - 1])) --para_end;
    if (para_end == 0) return {};

    // 向前扫描最近一个空白行分隔符（\r?\n[\t ]*\r?\n）作为当前段落起点
    size_t para_start = 0;
    size_t sep_start = 0;
    size_t i = para_end;
    while (i > 0) {
      --i;
      if (sr[i] != L'\n') continue;
      size_t j = i;
      if (j > 0 && sr[j - 1] == L'\r') --j;
      while (j > 0 && (sr[j - 1] == L' ' || sr[j - 1] == L'\t')) --j;
      if (j > 0 && sr[j - 1] == L'\n') {
        para_start = i + 1;
        sep_start = j - 1;
        if (sep_start > 0 && sr[sep_start - 1] == L'\r') --sep_start;
        break;
      }
    }
    std::wstring detail = normalizePreviewParagraph(sr.substr(para_start, para_end - para_start));
    if (!detail.empty()) return detail;
    if (para_start == 0) return {};
    para_end = sep_start;
  }
  return {};
}

void renderLiveReasoningBody(const std::shared_ptr<AppController>& ctrl,
                             const std::wstring& clean_sr,
                             const DshPalette& pal,
                             float body_fs,
                             float secondary_fs) {
  if (clean_sr.empty()) return;
  const float delta = body_fs - 14.f;
  ChatDisplayItem live_item;
  live_item.stable_id = 0x57A1000000000000ULL |
                        (static_cast<uint64_t>(std::max(0, ctrl->activeTurnCount())) << 24) |
                        static_cast<uint64_t>(ctrl->activeItems().size());
  live_item.kind = ChatDisplayItem::Kind::Reasoning;
  live_item.body = clean_sr;
  live_item.tool_done = false;
  el::ui::Box(el::Mod().fillMaxWidth().padding(22.f + delta, 4.f, 0.f, 4.f), [&]() {
    if (!ctrl->uiPluginHost().renderReasoningBody(live_item, pal, body_fs)) {
      el::ui::Key(fnv1a64("live_reasoning:default_md"), [&]() {
        const float compact_lh = 20.f + (secondary_fs - 13.f);
        el::ui::MarkdownProps rmp;
        rmp.markdown = clean_sr;
        rmp.fontSize = secondary_fs;
        rmp.lineHeightScale = compact_lh / std::max(9.f, secondary_fs);
        rmp.blockGap = 4.f;
        rmp.compact = true;
        rmp.codeThemeLight = L"dsh-compact-light";
        rmp.codeThemeDark = L"dsh-compact-dark";
        rmp.streaming = true;
        rmp.enableAnimate = true;
        rmp.showStreamingCaret = false;
        rmp.streamingAutoClose = true;
        rmp.animateBlockEnter = false;
        rmp.selectable = true;
        rmp.enableGfm = true;
        rmp.enableLatex = true;
        rmp.locale = ctrl->isEnglish() ? &el::ui::markdownLocaleEnUS() : &el::ui::markdownLocaleZhCN();
        rmp.onLinkClick = [ctrl](std::wstring_view url) { ctrl->openChatLink(url); };
        rmp.onSelectionChange = makeChatMarkdownSelectionHandler(ctrl, ChatMarkdownSelectionSite{
            .key = L"streaming:reasoning",
            .kind = QuoteSourceKind::Detail,
            .turn_key = std::to_wstring(ctrl->activeTurnCount()),
            .message_id = L"streaming:reasoning",
            .streaming = true,
            .settled = false,
        });
        el::ui::Markdown(rmp, el::Mod().fillMaxWidth());
      });
    }
  });
}

// 渲染平滑水平右缘渐隐（48px 线性渐变，通过有限约束 measure 占满父 Stack）
void renderRightEdgeFade(el::Color bg_color) {
  el::ui::PaintBoxProps pb;
  pb.measure = [](const el::Constraints& c) -> el::Size {
    return {std::isfinite(c.maxW) ? c.maxW : 0.f, std::isfinite(c.maxH) ? c.maxH : 0.f};
  };
  pb.paint = [bg_color](el::Canvas& cv, const el::Rect& r) {
    const float fw = std::min(48.f, r.w * 0.4f);
    if (fw <= 1.f) return;
    const el::Rect strip{r.right() - fw, r.y, fw, r.h};
    cv.fillRectGradient(strip, el::LinearGradient::horizontal(strip, bg_color.withAlpha(0.f), bg_color));
  };
  el::ui::PaintBox(pb, el::Mod().fillMaxSize());
}

}  // namespace

// 绘制期实时格式化运行计时 + 1.5s 周期扫光文本（跨编译单元供尾行视图复用）
void renderLiveDurationShimmer(int64_t anchor_ms,
                               bool english,
                               bool active,
                               float font_size,
                               el::Color base_col,
                               el::Color hi_col);

}  // namespace dsh::ui
