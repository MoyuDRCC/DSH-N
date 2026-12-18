#include "ui/views/chat/chat_views.h"

#include "base/time_utils.h"
#include "ui/model/process_grouper.h"
#include "ui/model/secret_text_masker.h"
#include "ui/model/tool_card_projector.h"
#include "ui/theme/dsh_icons.h"
#include "ui/theme/motion_primitives.h"
#include "ui/views/chat/action_card_view.h"
#include "ui/views/chat/chat_context_view.h"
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

// 渲染 15 类活动主导图标（严格对齐原版 ChatGroupSeat PROCESS_ICONS）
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

// 渲染整轮耗时标题：数字段切换等宽字体以获得等宽数字对齐（对齐原版 TurnProcessNodeView .durationNumber）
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

// 零分配剥离模型思维链前置的 <signature>...</signature> 元数据块及前导空白（对齐原版 reasoning-text.ts）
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

// 提取流式思考最新非空段落预览（对齐原版 process-activity.ts：\r?\n[\t ]*\r?\n 分段，折叠换行并 160 字省略截断）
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

StreamingTailState inspectStreamingTailState(const AppController& ctrl) {
  StreamingTailState st;
  if (!ctrl.isAgentRunning()) return st;

  st.has_live_group = hasLiveProcessGroupInActiveTurn(ctrl);
  st.has_stream_reasoning = hasVisibleReasoningText(ctrl.streamingReasoning());
  st.has_stream_text = hasVisibleStreamText(ctrl.streamingText());
  const auto policy = ChatPresentationPolicy::forMode(ctrl.config().step_display_mode);
  st.show_stream_reasoning =
      st.has_stream_reasoning && !(policy.step_grouping == StepGroupingMode::Collapsed && st.has_live_group);
  return st;
}

float resolveSecondaryFontSize(float body_fs) noexcept {
  // 对齐原版 --dsh-content-font-size-secondary：min(body - 1, max(13, body - 2))（10→9, 14→13, 15→13, 22→20）
  return std::min(body_fs - 1.f, std::max(13.f, body_fs - 2.f));
}

void renderTurnProcessItem(const std::shared_ptr<AppController>& ctrl,
                           const ChatDisplayItem& item,
                           const DshPalette& pal,
                           float body_fs) {
  // 对齐原版 TurnProcessNodeView：border-box 总高 33px+delta（32.5px 行 + 0.5px 底线），无状态色点，400 字重
  const float delta = body_fs - 14.f;
  auto hover_st = el::ui::UseState(false);
  const bool foldable = item.turn_foldable;
  const bool hot = foldable && hover_st.get();
  el::ui::Column(el::Mod().fillMaxWidth(), [&]() {
    el::ui::Row(
        el::Mod()
            .fillMaxWidth()
            .fixedHeight(32.5f + delta)
            .padding(0.f, 0.f, 0.f, 8.f)
            .gapSize(4.f)
            .alignItems(el::Align::Center)
            .cursorShape(foldable ? el::CursorShape::Hand : el::CursorShape::Arrow),
        makeHoverClickHandler(hover_st, foldable, [ctrl, id = item.stable_id]() { ctrl->toggleItemCollapsed(id); }),
        [&]() {
          const el::TokenId txt_tok =
              hot ? el::Tk::kColorTextSecondary : el::Tk::kColorTextPlaceholder;
          renderTurnProcessLabel(item.title, body_fs, txt_tok);
          if (foldable) {
            renderSpringChevron(!item.collapsed, 14.f,
                                hot ? pal.text_secondary : pal.text_tertiary, false);
          }
        });
    el::ui::Box(el::Mod().fillMaxWidth().fixedHeight(0.5f).background(pal.border_hairline));
  });
}

void renderProcessGroupItem(const std::shared_ptr<AppController>& ctrl,
                            const ChatDisplayItem& item,
                            const DshPalette& pal,
                            float body_fs) {
  const float delta = body_fs - 14.f;
  const float secondary_fs = resolveSecondaryFontSize(body_fs);
  auto grp_hover = el::ui::UseState(false);
  auto prev_open = el::ui::UseState(false);
  auto shown_title = el::ui::UseState(std::wstring{});
  auto shown_icon_cat = el::ui::UseState<uint8_t>(item.group_icon_cat);
  auto shown_since_ms = el::ui::UseState<double>(0.0);
  auto pending_title_timer = el::ui::UseState(false);
  if (item.group_header_hidden) return;
  const bool hot = grp_hover.get();
  const bool open = !item.collapsed;
  const el::Color fg = hot ? pal.text_secondary : pal.text_tertiary;

  // 对齐原版 process-groups.ts：一旦停止运行或流式正文出现，尾部 ProcessGroup 立即闭合（停扫光、切回汇总标题与主导图标）
  const bool effective_live =
      item.group_live && ctrl->isAgentRunning() && !hasVisibleStreamText(ctrl->streamingText());
  const uint8_t desired_icon_cat =
      effective_live ? item.group_icon_cat : (item.group_live ? item.group_closed_icon_cat : item.group_icon_cat);
  const std::wstring& desired_base_title =
      (item.group_live && !effective_live && !item.group_closed_title.empty()) ? item.group_closed_title : item.title;

  // 仅当本分组处于思考态（非工具执行态）且无工具详情时，实时读取流式思考最新段落作为副标题
  std::wstring live_detail = effective_live ? item.group_live_detail : std::wstring{};
  if (effective_live && live_detail.empty() &&
      item.group_icon_cat == static_cast<uint8_t>(ProcessActivityCategory::Thinking) &&
      ChatPresentationPolicy::forMode(ctrl->config().step_display_mode).live_process_detail &&
      !ctrl->streamingReasoning().empty()) {
    live_detail = extractLatestReasoningPreview(ctrl->streamingReasoning());
  }
  const std::wstring header_label =
      (effective_live && !live_detail.empty()) ? (desired_base_title + L" · " + live_detail) : desired_base_title;

  // 对齐原版 ChatGroupSeat useStableLiveProcessTitle：运行中图标与标题原子防抖 150ms，避免高低频切换时图文错配闪烁
  std::wstring display_header = header_label;
  uint8_t display_icon_cat = desired_icon_cat;
  if (effective_live) {
    const double now_ms = el::animationNowMs();
    if (shown_title.peek().empty()) {
      shown_title.mutate() = header_label;
      shown_icon_cat.mutate() = desired_icon_cat;
      shown_since_ms.mutate() = now_ms;
    } else if (shown_title.peek() != header_label || shown_icon_cat.peek() != desired_icon_cat) {
      const double elapsed = now_ms - shown_since_ms.peek();
      if (elapsed >= 150.0) {
        shown_title.mutate() = header_label;
        shown_icon_cat.mutate() = desired_icon_cat;
        shown_since_ms.mutate() = now_ms;
      } else if (!pending_title_timer.peek()) {
        pending_title_timer.mutate() = true;
        const double wait_sec = std::max(0.016, (150.0 - elapsed) / 1000.0);
        el::postDelayed(wait_sec, [pending_title_timer]() mutable {
          if (!pending_title_timer.valid()) return;
          pending_title_timer.mutate() = false;
          el::requestCompose();
        });
      }
    }
    display_header = shown_title.peek();
    display_icon_cat = shown_icon_cat.peek();
  } else {
    shown_title.mutate() = header_label;
    shown_icon_cat.mutate() = desired_icon_cat;
    shown_since_ms.mutate() = el::animationNowMs();
  }

  el::ui::Column(el::Mod().fillMaxWidth(), [&]() {
    el::ui::Row(
        el::Mod()
            .fillMaxWidth()
            .fixedHeight((open ? 32.f : 24.f) + delta)
            .padding(0.f, 0.f, 0.f, open ? 8.f : 0.f)
            .gapSize(6.f)
            .alignItems(el::Align::Center)
            .cursorShape(el::CursorShape::Hand),
        makeHoverClickHandler(grp_hover, true, [ctrl, id = item.stable_id]() { ctrl->toggleItemCollapsed(id); }),
        [&]() {
          const float ic_sz = 14.f + delta;
          renderCrossFadeSlotChevron(
              hot || open, open, ic_sz,
              [cat = display_icon_cat, ic_sz, fg]() { renderProcessActivityIcon(cat, ic_sz, fg); },
              fg, false);

          if (effective_live) {
            el::ui::Key(0x6B10u, [&]() {
              el::ui::TextShimmerProps sh;
              sh.text = display_header;
              sh.active = true;
              sh.fontSize = body_fs;
              sh.weight = 400;
              sh.baseColor = fg;
              sh.highlightColor = subtleShimmerHighlight(fg, ctrl->isDarkTheme());
              el::ui::TextShimmer(sh, el::Mod().growWeight(1.f));
            });
          } else {
            el::ui::Key(0x6B11u, [&]() {
              el::FontSpec gf = el::Tok::font(el::Tk::kFontBase);
              gf.size = body_fs;
              gf.weight = 400;
              gf.lineHeight = 24.f + delta;
              el::ui::TextProps tp{display_header, el::Tk::kFontBase,
                                   hot ? el::Tk::kColorTextSecondary : el::Tk::kColorTextPlaceholder};
              tp.fontSpec = &gf;
              tp.maxLines = 1;
              tp.ellipsis = true;
              el::ui::Text(tp, el::Mod().growWeight(1.f));
            });
          }
        });

    if (item.bounded_scroll_when_expanded) {
      el::ui::Key(0x6B01u, [&]() {
      auto prev_child_count = el::ui::UseState<size_t>(0);
      auto prev_max_scroll = el::ui::UseState<float>(0.f);
      auto follow_bottom = el::ui::UseState(true);
      auto last_scroll_seen = el::ui::UseState<float>(0.f);
      const bool just_opened = (open && !prev_open.peek());
      if (prev_open.peek() != open) {
        prev_open.mutate() = open;
        follow_bottom.mutate() = open && item.group_live;
        if (!open) {
          last_scroll_seen.mutate() = 0.f;
          prev_max_scroll.mutate() = 0.f;
        }
      }

      renderAnimatedDisclosure(open, [&]() {
        const float win_h = el::currentWindow() ? el::currentWindow()->size().h : 840.f;
        const float max_box_h = std::min(400.f, std::max(80.f, win_h * 0.5f));
        const auto& all = ctrl->activeItems();
        size_t child_count = 0;
        const std::wstring clean_live_sr =
            item.group_live ? stripReasoningSignature(ctrl->streamingReasoning()) : std::wstring{};

        el::NodeRef scroll_ref{};
        auto scroll_ref_box = el::ui::UseMemo<std::shared_ptr<el::NodeRef>>(
            1u, []() { return std::make_shared<el::NodeRef>(); });
        el::ui::Box(
            el::Mod().fillMaxWidth(),
            [follow_bottom, scroll_ref_box](el::Event& ev) mutable {
              if (ev.type == el::EventType::Wheel) {
                // 用户上滚立即脱离贴底跟随；向下滚动后在 Scroll 节点消费完滚轮再读取真实位置判断是否重吸底
                if (ev.wheel > 0.f) {
                  follow_bottom.mutate() = false;
                } else if (ev.wheel < 0.f && scroll_ref_box) {
                  el::postDelayed(0.0, [scroll_ref_box, follow_bottom]() mutable {
                    if (!follow_bottom.valid() || !scroll_ref_box || !scroll_ref_box->valid()) return;
                    const float cur = el::nodeScrollOffset(*scroll_ref_box);
                    const float max_off = el::nodeScrollMaxOffset(*scroll_ref_box);
                    if (max_off <= 1.f || cur >= max_off - 24.f) {
                      follow_bottom.mutate() = true;
                    }
                  });
                }
              }
              return false;
            },
            [&]() {
              scroll_ref = renderBoundedScrollContainer(
                  max_box_h, true, pal.bg_canvas, 24.f, 6.f, 4.f,
                  [&]() {
                    for (const auto& it : all) {
                      if (it.parent_group_id == item.stable_id) {
                        ++child_count;
                        renderChatItem(ctrl, it, pal, true);
                      }
                    }
                    // 运行中分组展开时提供完整可点击展开的实时思考行（支持查看 CoT 译文与完整思考正文）
                    if (item.group_live && !clean_live_sr.empty()) {
                      ++child_count;
                      el::ui::Key(0x6B20u, [&]() {
                        auto lr_hover = el::ui::UseState(false);
                        const bool lr_open = ctrl->isLiveReasoningOpen();
                        const bool lr_hot = lr_hover.get();
                        const el::Color lr_fg = lr_hot ? pal.text_secondary : pal.text_tertiary;
                        const std::wstring preview_line = extractLatestReasoningPreview(clean_live_sr);
                        el::ui::Column(el::Mod().fillMaxWidth(), [&]() {
                          el::ui::Row(
                              el::Mod()
                                  .fillMaxWidth()
                                  .fixedHeight(24.f + delta)
                                  .gapSize(6.f)
                                  .alignItems(el::Align::Center)
                                  .cursorShape(el::CursorShape::Hand),
                              makeHoverClickHandler(lr_hover, true, [ctrl]() {
                                ctrl->setLiveReasoningOpen(!ctrl->isLiveReasoningOpen());
                              }),
                              [&]() {
                                renderCrossFadeIconChevron(
                                    lr_hot || lr_open, lr_open, DshIcon::ThinkBulb, 14.f + delta, lr_fg, lr_fg, false);
                                const std::wstring shimmer_txt =
                                    (lr_open || preview_line.empty())
                                        ? std::wstring(ctrl->tr(L"思考", L"Think"))
                                        : (std::wstring(ctrl->tr(L"思考", L"Think")) + L" · " + preview_line);
                                el::ui::TextShimmerProps rsh;
                                rsh.text = shimmer_txt;
                                rsh.active = true;
                                rsh.fontSize = secondary_fs;
                                rsh.weight = 400;
                                rsh.baseColor = lr_fg;
                                rsh.highlightColor = subtleShimmerHighlight(lr_fg, ctrl->isDarkTheme());
                                el::ui::TextShimmer(rsh, el::Mod().growWeight(1.f));
                              });
                          renderAnimatedDisclosure(lr_open, [&]() {
                            renderLiveReasoningBody(ctrl, clean_live_sr, pal, body_fs, secondary_fs);
                          });
                        });
                      });
                    }
                  });
              if (scroll_ref_box) *scroll_ref_box = scroll_ref;
            });

        // 基于真实 maxScroll 检查用户是否拖拽滚动条脱离底部，并监听内容高度增长同步贴底
        float cur_max_off = 0.f;
        if (scroll_ref.valid()) {
          const float cur_off = el::nodeScrollOffset(scroll_ref);
          cur_max_off = el::nodeScrollMaxOffset(scroll_ref);
          if (follow_bottom.peek() && cur_max_off > 24.f && cur_off + 24.f < cur_max_off &&
              last_scroll_seen.peek() > cur_off + 4.f) {
            follow_bottom.mutate() = false;
          }
          last_scroll_seen.mutate() = cur_off;
        }

        const bool grew = (child_count > prev_child_count.peek()) ||
                          (cur_max_off > prev_max_scroll.peek() + 2.f);
        prev_child_count.mutate() = child_count;
        prev_max_scroll.mutate() = cur_max_off;
        if (item.group_live && scroll_ref.valid() && (just_opened || (grew && follow_bottom.peek()))) {
          el::postDelayed(0.02, [scroll_ref, follow_bottom, last_scroll_seen]() mutable {
            if (follow_bottom.valid() && last_scroll_seen.valid() &&
                scroll_ref.valid() && follow_bottom.peek()) {
              el::setScrollOffset(scroll_ref, 1e6f);
              last_scroll_seen.mutate() = el::nodeScrollOffset(scroll_ref);
            }
          });
        }
      });
      });
    }
  });
}

void renderReasoningItem(const std::shared_ptr<AppController>& ctrl,
                         const ChatDisplayItem& item,
                         const DshPalette& pal,
                         float body_fs,
                         float secondary_fs) {
  const float delta = body_fs - 14.f;
  const auto policy = ChatPresentationPolicy::forMode(ctrl->config().step_display_mode);
  auto row_hover = el::ui::UseState(false);
  const bool hot = row_hover.get();
  const el::Color fg = hot ? pal.text_secondary : pal.text_tertiary;
  const el::TokenId txt_tok = hot ? el::Tk::kColorTextSecondary : el::Tk::kColorTextPlaceholder;

  el::ui::Column(el::Mod().fillMaxWidth(), [&]() {
    el::ui::Row(
        el::Mod()
            .fillMaxWidth()
            .fixedHeight(24.f + delta)
            .gapSize(6.f)
            .alignItems(el::Align::Center)
            .cursorShape(el::CursorShape::Hand),
        makeHoverClickHandler(row_hover, true, [ctrl, id = item.stable_id]() { ctrl->toggleItemCollapsed(id); }),
        [&]() {
          renderCrossFadeIconChevron(hot || !item.collapsed, !item.collapsed,
                                     DshIcon::ThinkBulb, 14.f + delta, fg, fg, false);

          el::FontSpec hf = el::Tok::font(el::Tk::kFontBase);
          hf.size = secondary_fs;
          hf.weight = 400;
          hf.lineHeight = 24.f + delta;
          el::ui::TextProps tp{item.title, el::Tk::kFontBase, txt_tok};
          tp.fontSpec = &hf;
          el::ui::Text(tp);

          if (item.collapsed && policy.settled_reasoning_preview && !item.tool_summary.empty()) {
            el::ui::Box(el::Mod().padding(2.f, 0.f), [&]() {
              el::ui::Box(el::Mod().fixedWidth(2.f).fixedHeight(2.f).background(pal.text_muted).radius(1.f));
            });
            el::FontSpec pf = el::Tok::font(el::Tk::kFontBase);
            pf.size = secondary_fs;
            pf.lineHeight = 20.f + (secondary_fs - 13.f);
            el::ui::TextProps pp{item.tool_summary, el::Tk::kFontBase, txt_tok};
            pp.fontSpec = &pf;
            pp.maxLines = 1;
            pp.ellipsis = true;
            el::ui::Text(pp, el::Mod().growWeight(1.f));
          }
        });

    renderAnimatedDisclosure(!item.collapsed, [&]() {
      el::ui::Box(el::Mod().fillMaxWidth().padding(22.f + delta, 4.f, 0.f, 4.f), [&]() {
        if (!ctrl->uiPluginHost().renderReasoningBody(item, pal, body_fs)) {
          el::ui::Key(fnv1a64("reasoning:default_md"), [&]() {
            const float compact_lh = 20.f + (secondary_fs - 13.f);
            el::ui::MarkdownProps rmp;
            rmp.markdown = item.body;
            rmp.fontSize = secondary_fs;
            rmp.lineHeightScale = compact_lh / std::max(9.f, secondary_fs);
            rmp.blockGap = 4.f;
            rmp.compact = true;
            rmp.codeThemeLight = L"dsh-compact-light";
            rmp.codeThemeDark = L"dsh-compact-dark";
            rmp.selectable = true;
            rmp.enableGfm = true;
            rmp.enableLatex = true;
            rmp.locale = ctrl->isEnglish() ? &el::ui::markdownLocaleEnUS() : &el::ui::markdownLocaleZhCN();
            rmp.onLinkClick = [ctrl](std::wstring_view url) { ctrl->openChatLink(url); };
            el::ui::Markdown(rmp, el::Mod().fillMaxWidth());
          });
        }
      });
    });
  });
}

void renderModelRetryItem(const std::shared_ptr<AppController>& ctrl,
                          const ChatDisplayItem& item,
                          const DshPalette& pal,
                          float body_fs,
                          float secondary_fs) {
  // 对齐原版 MessageItem ModelRetry：前导图标（Warning/Wifi/WifiOff）悬停切箭头、完整状态机、锚定落盘时间戳与 Inspect 入口
  const float delta = body_fs - 14.f;
  const bool en = ctrl->isEnglish();
  const auto policy = ChatPresentationPolicy::forMode(ctrl->config().step_display_mode);
  const float row_fs = (policy.step_grouping != StepGroupingMode::None) ? body_fs : secondary_fs;

  auto retry_hover = el::ui::UseState(false);
  auto fallback_anchor_ms = el::ui::UseState<int64_t>(0);
  auto tick_armed = el::ui::UseState(false);
  auto tick_gen = el::ui::UseState<int>(0);
  const bool hot = retry_hover.get();

  const bool is_scheduled = (item.retry_state == ChatDisplayItem::RetryState::Scheduled);
  const bool is_started = (item.retry_state == ChatDisplayItem::RetryState::Started);
  const bool is_cancelled = (item.retry_state == ChatDisplayItem::RetryState::Cancelled);
  const bool is_failed = (item.retry_state == ChatDisplayItem::RetryState::Failed);
  const bool is_active_retry = ctrl->isAgentRunning() && (is_scheduled || is_started);

  const int64_t now_ms = nowEpochMs();
  if (fallback_anchor_ms.peek() == 0) fallback_anchor_ms.mutate() = now_ms;
  const int64_t anchor_ms = (item.retry_event_ms > 0) ? item.retry_event_ms : fallback_anchor_ms.peek();
  const int64_t deadline_ms = anchor_ms + item.retry_delay_ms;
  const int64_t rem_ms = (is_active_retry && is_scheduled && item.retry_delay_ms > 0)
                             ? std::max<int64_t>(0, deadline_ms - now_ms)
                             : 0;
  const bool counting = (rem_ms > 0);
  if (counting) {
    (void)tick_gen.get();
    if (!tick_armed.peek()) {
      tick_armed.mutate() = true;
      el::postDelayed(0.25, [tick_armed, tick_gen]() mutable {
        if (!tick_armed.valid() || !tick_gen.valid()) return;
        tick_armed.mutate() = false;
        tick_gen.set(tick_gen.peek() + 1);
      });
    }
  }

  // 对齐原版 MessageItem ModelRetry：失败态仅切换 WifiOff 图标，文字维持常规弱化色不整行标红
  const el::Color fg = hot ? pal.text_secondary : pal.text_tertiary;
  const el::TokenId txt_tok = hot ? el::Tk::kColorTextSecondary : el::Tk::kColorTextPlaceholder;
  const std::wstring max_s = (item.retry_infinite || item.retry_max <= 0) ? L"∞" : std::to_wstring(item.retry_max);
  const std::wstring attempt_tag = en ? (L" (" + std::to_wstring(item.retry_attempt) + L"/" + max_s + L")")
                                      : (L"（" + std::to_wstring(item.retry_attempt) + L"/" + max_s + L"）");

  std::wstring base_lbl;
  if (is_active_retry) {
    base_lbl = (en ? L"Retrying model request" : L"正在重试模型请求") + attempt_tag;
  } else if (is_cancelled) {
    base_lbl = (en ? L"Model request retry cancelled" : L"模型请求重试已取消") + attempt_tag;
  } else if (is_started || is_failed) {
    base_lbl = (en ? L"Retried model request" : L"已重试模型请求") + attempt_tag;
  } else {
    base_lbl = (en ? L"Scheduled model request retry" : L"等待重试模型请求") + attempt_tag;
  }

  const int64_t sec_ms = counting ? rem_ms : item.retry_delay_ms;
  const bool show_sec = (!is_started || counting) && sec_ms > 0;
  const int sec = std::max(1, static_cast<int>((sec_ms + 999) / 1000));
  const std::wstring sec_lbl = std::to_wstring(sec) + L"s";

  el::ui::Column(el::Mod().fillMaxWidth(), [&]() {
    el::ui::Row(
        el::Mod()
            .fillMaxWidth()
            .minSize(0.f, 24.f + delta)
            .gapSize(6.f)
            .alignItems(el::Align::Center)
            .cursorShape(el::CursorShape::Hand),
        makeHoverClickHandler(retry_hover, true, [ctrl, id = item.stable_id]() { ctrl->toggleItemCollapsed(id); }),
        [&]() {
          const float ic_sz = 14.f + delta;
          const DshIcon lead_ic = (item.error_code == L"EMPTY_RESPONSE")
                                      ? DshIcon::WarningTriangle
                                      : (is_failed ? DshIcon::WifiOff : DshIcon::Wifi);
          renderCrossFadeIconChevron(hot || !item.collapsed, !item.collapsed, lead_ic, ic_sz, fg, fg, false);

          if (is_active_retry) {
            el::ui::Key(0x6D10u, [&]() {
              el::ui::TextShimmerProps sh;
              sh.text = base_lbl;
              sh.active = true;
              sh.fontSize = row_fs;
              sh.weight = 400;
              sh.baseColor = fg;
              sh.highlightColor = subtleShimmerHighlight(fg, ctrl->isDarkTheme());
              el::ui::TextShimmer(sh);
            });
          } else {
            el::ui::Key(0x6D11u, [&]() {
              el::FontSpec rf = el::Tok::font(el::Tk::kFontBase);
              rf.size = row_fs;
              rf.weight = 400;
              rf.lineHeight = 20.f + (row_fs - 13.f);
              el::ui::TextProps rp{base_lbl, el::Tk::kFontBase, txt_tok};
              rp.fontSpec = &rf;
              el::ui::Text(rp);
            });
          }

          if (show_sec) {
            el::ui::Box(el::Mod().padding(2.f, 0.f), [&]() {
              el::ui::Box(el::Mod().fixedWidth(2.f).fixedHeight(2.f).background(pal.text_muted).radius(1.f));
            });
            el::FontSpec sf = el::Tok::font(el::Tk::kFontMono);
            sf.size = row_fs;
            sf.weight = 400;
            sf.lineHeight = 20.f + (row_fs - 13.f);
            el::ui::TextProps sp{sec_lbl, el::Tk::kFontMono, txt_tok};
            sp.fontSpec = &sf;
            el::ui::Text(sp);
          }
        });

    renderAnimatedDisclosure(!item.collapsed, [&]() {
      const float detail_lh = 18.f + (secondary_fs - 13.f);
      // 脱敏与本地化文案已在投影层通过 formatFailureMessage 统一完成
      const std::wstring& reason_w = item.body;
      el::ui::Column(el::Mod().fillMaxWidth().padding(22.f + delta, 3.f, 0.f, 2.f).gapSize(4.f), [&]() {
        if (item.retry_delay_ms > 0) {
          el::ui::Row(el::Mod().fillMaxWidth().gapSize(4.f).alignItems(el::Align::Center), [&]() {
            el::FontSpec kf = el::Tok::font(el::Tk::kFontBase);
            kf.size = secondary_fs;
            kf.lineHeight = detail_lh;
            el::ui::TextProps kp{en ? L"Retry delay: " : L"重试延迟：", el::Tk::kFontBase, el::Tk::kColorTextSecondary};
            kp.fontSpec = &kf;
            el::ui::Text(kp);

            const std::wstring ms_val =
                std::to_wstring(item.retry_delay_ms) + (en ? L"ms" : L"毫秒");
            el::FontSpec vf = el::Tok::font(el::Tk::kFontBase);
            vf.size = secondary_fs;
            vf.lineHeight = detail_lh;
            el::ui::TextProps vp{ms_val, el::Tk::kFontBase, el::Tk::kColorTextPlaceholder};
            vp.fontSpec = &vf;
            el::ui::Text(vp);
          });
        }
        if (!reason_w.empty()) {
          el::ui::Row(el::Mod().fillMaxWidth().gapSize(4.f).alignItems(el::Align::Start), [&]() {
            el::FontSpec kf = el::Tok::font(el::Tk::kFontBase);
            kf.size = secondary_fs;
            kf.lineHeight = detail_lh;
            el::ui::TextProps kp{en ? L"Failure reason: " : L"失败原因：", el::Tk::kFontBase, el::Tk::kColorTextSecondary};
            kp.fontSpec = &kf;
            el::ui::Text(kp);

            el::FontSpec ef = el::Tok::font(el::Tk::kFontBase);
            ef.size = secondary_fs;
            ef.lineHeight = detail_lh;
            el::ui::TextProps ep{reason_w, el::Tk::kFontBase, el::Tk::kColorTextPlaceholder};
            ep.fontSpec = &ef;
            ep.selectable = true;
            el::ui::Text(ep, el::Mod().growWeight(1.f));
          });
        }
        el::ui::Row(el::Mod().fillMaxWidth().padding(0.f, 2.f, 0.f, 0.f), [&]() {
          renderHoverSurface(
              el::LayoutKind::Row,
              el::Mod().fixedHeight(22.f).padding(8.f, 0.f).gapSize(4.f).alignItems(el::Align::Center)
                  .cursorShape(el::CursorShape::Hand),
              el::Color(0u), pal.bg_hover, 6.f, pal.border_l1, 0.5f,
              el::ui::makeActivatableHandler([ctrl, seq = item.seq]() {
                ctrl->inspectToolCallInTrajectory({}, seq);
              }),
              [&]() {
                el::FontSpec bf = el::Tok::font(el::Tk::kFontBase);
                bf.size = 12.f;
                el::ui::TextProps bp{en ? L"Inspect" : L"查看", el::Tk::kFontBase, el::Tk::kColorTextSecondary};
                bp.fontSpec = &bf;
                el::ui::Text(bp);
              },
              el::Color(0u), true);
        });
      });
    });
  });
}

// 绘制期实时格式化运行计时 + 1.5s 周期扫光文本（零 compose/layout，彻底消除每秒全树重组定时器）
void renderLiveDurationShimmer(int64_t anchor_ms,
                               bool english,
                               bool active,
                               float font_size,
                               el::Color base_col,
                               el::Color hi_col) {
  struct LiveDurCache {
    std::wstring last_text;
    float last_w = -1.f;
    float last_font_size = -1.f;
    float text_w = 0.f;
  };
  el::ui::Key(0x4C445348ULL, [&]() {
    auto tick = usePaintTick();
    auto cache = el::ui::UseMemo<std::shared_ptr<LiveDurCache>>(
        0x4C444348u, []() { return std::make_shared<LiveDurCache>(); });
    el::ui::PaintBoxProps pb;
    pb.paint = [anchor_ms, english, active, font_size, base_col, hi_col, tick, cache](
                   el::Canvas& cv, const el::Rect& r) {
      const int64_t raw_elapsed = std::max<int64_t>(0, nowEpochMs() - anchor_ms);
      const int64_t elapsed_ms = std::max<int64_t>(1000, raw_elapsed);
      const std::wstring dur_txt = formatRunDuration(elapsed_ms, english);
      const std::wstring status_line =
          english ? (L"Deep diving for " + dur_txt + L" ···")
                  : (L"深度求索中，用时 " + dur_txt + L" ···");

      el::FontSpec font = el::Tok::font(el::Tk::kFontBase);
      font.size = font_size;
      font.weight = 400;
      font.lineHeight = 0.f;
      font.tabularNums = true; // 等宽数字避免计时跳秒时末尾「···」水平抖动

      el::paintText(cv, status_line, font, r, base_col, el::Align::Start, false, true);
      if (!active) return;

      const double next_sec_delay =
          std::max(0.05, static_cast<double>(1000 - (raw_elapsed % 1000)) / 1000.0 + 0.01);
      if (el::isReducedMotion()) {
        schedulePaintTick(tick, r, 2.f, next_sec_delay);
        return;
      }

      constexpr double kPeriodMs = 1500.0;
      constexpr double kActiveSpan = 2.0 / 3.0;
      const double raw_phase = std::fmod(el::animationNowMs(), kPeriodMs) / kPeriodMs;
      if (raw_phase < kActiveSpan) {
        if (cache->last_text != status_line || std::abs(cache->last_w - r.w) > 0.5f ||
            std::abs(cache->last_font_size - font_size) > 0.1f) {
          cache->last_text = status_line;
          cache->last_w = r.w;
          cache->last_font_size = font_size;
          cache->text_w = std::min(r.w, std::max(24.f, el::measureText(status_line, font, r.w, false).w));
        }
        const float sweep = static_cast<float>(raw_phase / kActiveSpan);
        const float band_w = std::max(24.f, cache->text_w * 0.32f);
        const float center_x = r.x - band_w * 0.5f + sweep * (cache->text_w + band_w);

        static constexpr float kBandFracs[4] = {1.00f, 0.74f, 0.50f, 0.28f};
        static constexpr float kBandAlphas[4] = {0.22f, 0.48f, 0.76f, 1.00f};
        for (int bi = 0; bi < 4; ++bi) {
          const float half_w = band_w * 0.5f * kBandFracs[bi];
          const float x0 = std::max(r.x, center_x - half_w);
          const float x1 = std::min(r.right(), center_x + half_w);
          if (x1 - x0 <= 0.5f) continue;
          cv.pushClip(el::Rect{x0, r.y, x1 - x0, r.h});
          el::paintText(cv, status_line, font, r, base_col.mix(hi_col, kBandAlphas[bi]),
                        el::Align::Start, false, true);
          cv.popClip();
        }
        schedulePaintTick(tick, r, 2.f, 1.0 / 30.0);
      } else {
        const double rem_rest = std::max(0.016, (1.0 - raw_phase) * kPeriodMs / 1000.0 + 0.004);
        schedulePaintTick(tick, r, 2.f, std::min(rem_rest, next_sec_delay));
      }
    };
    el::ui::PaintBox(pb, el::Mod().growWeight(1.f).fixedHeight(std::max(18.f, font_size * 1.45f)));
  });
}

void renderStreamingTailRow(const std::shared_ptr<AppController>& ctrl,
                            const DshPalette& pal,
                            const std::vector<size_t>& visible_indices) {
  const float body_fs = ctrl->resolvedBodyFontSize();
  const float delta = body_fs - 14.f;
  const float secondary_fs = resolveSecondaryFontSize(body_fs);
  const auto policy = ChatPresentationPolicy::forMode(ctrl->config().step_display_mode);

  // 持久锚定 turn/start 时间戳（滚动卸载重挂不归零），仅当尚未收到 turn/start 时以首次挂载时刻兜底
  auto fallback_start_ms = el::ui::UseState<int64_t>(0);
  auto stream_reason_hover = el::ui::UseState(false);
  auto link_ctx_url = el::ui::UseState(std::wstring{});
  auto link_ctx_pos = el::ui::UseState<el::Point>({0.f, 0.f});
  auto link_ctx_open = el::ui::UseState(false);

  const bool running_now = ctrl->isAgentRunning();
  const bool holding_only = !running_now && ctrl->isTailHolding();

  if (fallback_start_ms.peek() == 0) fallback_start_ms.mutate() = nowEpochMs();
  const int64_t anchor_ms = ctrl->activeTurnStartMs() > 0 ? ctrl->activeTurnStartMs() : fallback_start_ms.peek();

  const auto& all_items = ctrl->activeItems();
  // 检查当前列表末尾是否已存在运行中 ProcessGroup（避免在 compact/standard 模式下与流式思考行重复展示）
  const bool has_live_group = hasLiveProcessGroupInActiveTurn(*ctrl);

  // 流式预处理缓存：仅在原文长度或首尾指纹变化时重算，避免滚动/悬停/光标帧重复剥离与拷贝
  struct LiveTextPrepCache {
    size_t raw_sr_size = 0;
    uint64_t raw_sr_fp = 0;
    std::wstring clean_sr;
    size_t raw_txt_size = 0;
    uint64_t raw_txt_fp = 0;
    std::wstring clean_txt;
  };
  auto prep_cache = el::ui::UseMemo<std::shared_ptr<LiveTextPrepCache>>(
      0x57B0u, []() { return std::make_shared<LiveTextPrepCache>(); });
  auto fingerprintW = [](const std::wstring& s) noexcept -> uint64_t {
    uint64_t h = 14695981039346656037ull ^ s.size();
    const size_t n = s.size();
    const size_t head = std::min<size_t>(n, 32);
    for (size_t i = 0; i < head; ++i) h = (h ^ static_cast<uint64_t>(s[i])) * 1099511628211ull;
    const size_t tail_start = (n > 64) ? (n - 64) : head;
    for (size_t i = tail_start; i < n; ++i) h = (h ^ static_cast<uint64_t>(s[i])) * 1099511628211ull;
    return h;
  };

  // 先剥离 <signature> 再判断是否有可见思考文本，防止签名流阶段闪现空「思考」行
  const auto& raw_sr = ctrl->streamingReasoning();
  if (!running_now || raw_sr.empty()) {
    prep_cache->raw_sr_size = 0;
    prep_cache->raw_sr_fp = 0;
    prep_cache->clean_sr.clear();
  } else {
    const uint64_t fp = fingerprintW(raw_sr);
    if (prep_cache->raw_sr_size != raw_sr.size() || prep_cache->raw_sr_fp != fp) {
      prep_cache->clean_sr = stripReasoningSignature(raw_sr);
      prep_cache->raw_sr_size = raw_sr.size();
      prep_cache->raw_sr_fp = fp;
    }
  }
  const std::wstring& clean_sr = prep_cache->clean_sr;
  const bool has_stream_reasoning = running_now && !clean_sr.empty();

  const auto& raw_txt = ctrl->streamingText();
  if (!running_now || raw_txt.empty()) {
    prep_cache->raw_txt_size = 0;
    prep_cache->raw_txt_fp = 0;
    prep_cache->clean_txt.clear();
  } else {
    const uint64_t fp = fingerprintW(raw_txt);
    if (prep_cache->raw_txt_size != raw_txt.size() || prep_cache->raw_txt_fp != fp) {
      prep_cache->clean_txt = stripActionCardFencesForDisplay(raw_txt, true);
      prep_cache->raw_txt_size = raw_txt.size();
      prep_cache->raw_txt_fp = fp;
    }
  }
  const std::wstring& clean_stream = prep_cache->clean_txt;
  const bool has_stream_text = hasNonWhitespace(clean_stream);

  const bool show_stream_reasoning =
      has_stream_reasoning && !(policy.step_grouping == StepGroupingMode::Collapsed && has_live_group);

  el::ui::Column(el::Mod().fillMaxWidth(), [&]() {
    // 1. 流式思考区（独立 Key 隔离条件子树的 Hook 槽位，展开态由 AppController 托管以跨落盘无缝继承）
    if (show_stream_reasoning) {
      el::ui::Key(0x57A1u, [&]() {
      const std::wstring preview_line = extractLatestReasoningPreview(clean_sr);
      const bool r_open = ctrl->isLiveReasoningOpen();
      const bool r_hot = stream_reason_hover.get();
      const el::Color r_fg = r_hot ? pal.text_secondary : pal.text_tertiary;
      const bool reasoning_active = !has_stream_text;

      el::ui::Column(el::Mod().fillMaxWidth(), [&]() {
        el::ui::Row(
            el::Mod()
                .fillMaxWidth()
                .fixedHeight(24.f + delta)
                .gapSize(6.f)
                .alignItems(el::Align::Center)
                .cursorShape(el::CursorShape::Hand),
            makeHoverClickHandler(stream_reason_hover, true, [ctrl]() {
              ctrl->setLiveReasoningOpen(!ctrl->isLiveReasoningOpen());
            }),
            [&]() {
              renderCrossFadeIconChevron(r_hot || r_open, r_open, DshIcon::ThinkBulb, 14.f + delta, r_fg, r_fg, false);
              if (policy.step_grouping == StepGroupingMode::Collapsed) {
                el::ui::Key(0x57A8u, [&]() {
                  // 首步纯思考在流式正文开始后立即切为闭合态文案「已思考」，与落盘后的 ProcessGroup 零跳变衔接
                  std::wstring grp_lbl =
                      reasoning_active
                          ? ProcessActivityCounts::formatLiveVerb(ProcessActivityCategory::Thinking, ctrl->isEnglish())
                          : std::wstring(ctrl->tr(L"已思考", L"Thought"));
                  if (reasoning_active && policy.live_process_detail && !preview_line.empty()) {
                    grp_lbl += L" · " + preview_line;
                  }
                  el::ui::TextShimmerProps sh;
                  sh.text = grp_lbl;
                  sh.active = reasoning_active;
                  sh.fontSize = body_fs;
                  sh.weight = 400;
                  sh.baseColor = r_fg;
                  sh.highlightColor = subtleShimmerHighlight(r_fg, ctrl->isDarkTheme());
                  el::ui::TextShimmer(sh, el::Mod().growWeight(1.f));
                });
              } else {
                el::ui::Key(0x57A9u, [&]() {
                  const std::wstring unified =
                      (!r_open && !preview_line.empty())
                          ? (std::wstring(ctrl->tr(L"思考", L"Think")) + L" · " + preview_line)
                          : std::wstring(ctrl->tr(L"思考", L"Think"));
                  el::ui::Stack(
                      el::Mod()
                          .growWeight(1.f)
                          .fixedHeight(24.f + delta)
                          .alignItems(el::Align::Start)
                          .justifyContent(el::Justify::Center)
                          .clipContent(),
                      [&]() {
                        el::ui::TextShimmerProps psh;
                        psh.text = unified;
                        psh.active = reasoning_active;
                        psh.fontSize = secondary_fs;
                        psh.weight = 400;
                        psh.baseColor = r_fg;
                        psh.highlightColor = subtleShimmerHighlight(r_fg, ctrl->isDarkTheme());
                        psh.ellipsis = false;
                        el::ui::TextShimmer(psh, el::Mod().fillMaxWidth());
                        if (!r_open && !preview_line.empty()) renderRightEdgeFade(pal.bg_canvas);
                      });
                });
              }
            });

        renderAnimatedDisclosure(r_open, [&]() {
          renderLiveReasoningBody(ctrl, clean_sr, pal, body_fs, secondary_fs);
        });
      });
      });
    }

    // 2. 流式助手正文（复用 buildChatMarkdownProps，确保流式→落盘零样式跳变，支持图片与链接右键菜单）
    if (has_stream_text) {
      el::ui::Key(0x57A2u, [&]() {
        const int active_t = ctrl->activeTurnNav().empty() ? 1 : ctrl->activeTurnNav().back().turn;
        el::ui::Box(el::Mod().fillMaxWidth().padding(0.f, show_stream_reasoning ? 12.f : 0.f, 0.f, 0.f), [&]() {
          auto mp = buildChatMarkdownProps(
              ctrl, clean_stream, body_fs, active_t, true, {},
              [link_ctx_url, link_ctx_pos, link_ctx_open](std::wstring_view url, el::Point p) mutable {
                link_ctx_url.set(std::wstring(url));
                link_ctx_pos.set(p);
                link_ctx_open.set(true);
              });
          el::ui::Markdown(mp, el::Mod().fillMaxWidth());
        });
      });
    }
    if (link_ctx_open.get()) {
      el::ui::Key(0x57A3u, [&]() {
        const std::wstring cur_url = link_ctx_url.get();
        const el::Point pos = link_ctx_pos.get();
        el::OverlaySpec os;
        os.z = static_cast<int32_t>(el::Tok::number(el::Tk::kZMessage));
        os.hasAnchorRect = true;
        os.anchorRect = {pos.x, pos.y, 1.f, 1.f};
        os.placement = el::Placement::BelowStart;
        os.dismissOnOutsideClick = true;
        os.onDismiss = [link_ctx_open]() mutable { link_ctx_open.set(false); };
        el::EmitSpec mspec;
        mspec.kind = el::ComponentKind::Box;
        mspec.layout = el::LayoutKind::Column;
        mspec.hitTestable = true;
        el::EmitOverlay(
            os, mspec,
            el::Mod().minSize(188.f, 0.f).background(pal.bg_elevated)
                .border(pal.border_card, 0.5f).radius(12.f).padding(4.f).gapSize(2.f),
            [&]() {
              auto emitAct = [&](std::wstring_view lbl, DshIcon ic, std::function<void()> fn) {
                renderHoverSurface(
                    el::LayoutKind::Row,
                    el::Mod().fillMaxWidth().fixedHeight(28.f).padding(8.f, 0.f).gapSize(8.f)
                        .alignItems(el::Align::Center).cursorShape(el::CursorShape::Hand),
                    el::Color(0u), pal.bg_hover, 8.f, el::Color(0u), 0.f,
                    el::ui::makeClickHandler([link_ctx_open, f = std::move(fn)]() mutable {
                      link_ctx_open.set(false);
                      if (f) f();
                    }),
                    [&]() {
                      renderDshIcon(ic, 13.f, pal.text_secondary);
                      el::FontSpec lf = el::Tok::font(el::Tk::kFontBase);
                      lf.size = 12.5f;
                      el::ui::TextProps tp{lbl, el::Tk::kFontBase, el::Tk::kColorTextPrimary};
                      tp.fontSpec = &lf;
                      el::ui::Text(tp);
                    });
              };
              emitAct(ctrl->tr(L"在侧栏打开", L"Open in sidebar"), DshIcon::PanelRight,
                      [ctrl, cur_url]() { ctrl->openChatLink(cur_url); });
              emitAct(ctrl->tr(L"在浮窗打开", L"Open in floating pane"), DshIcon::Maximize,
                      [ctrl, cur_url]() { ctrl->openChatLinkInFloat(cur_url); });
              emitAct(ctrl->tr(L"在默认应用中打开", L"Open in default app"), DshIcon::ExternalLink,
                      [ctrl, cur_url]() { ctrl->openExternalPath(cur_url); });
              emitAct(ctrl->tr(L"复制链接 / 路径", L"Copy link / path"), DshIcon::Copy,
                      [ctrl, cur_url]() {
                        ctrl->copyTextWithToast(cur_url, std::wstring(ctrl->tr(L"已复制链接", L"Copied link")));
                      });
            });
      });
    }

    // 3. 底部 RunningStatus（对齐原版 ChatView .running：TurnTail 下方自动抑制，holding 态隐形占位防闪塌）
    const bool tail_follows_turn_tail =
        !show_stream_reasoning && !has_stream_text && !visible_indices.empty() &&
        visible_indices.back() < all_items.size() &&
        all_items[visible_indices.back()].kind == ChatDisplayItem::Kind::TurnTail;
    if (tail_follows_turn_tail) return;

    const bool preceded_by_steering =
        !show_stream_reasoning && !has_stream_text && !visible_indices.empty() &&
        visible_indices.back() < all_items.size() &&
        all_items[visible_indices.back()].kind == ChatDisplayItem::Kind::Steering;

    bool preceded_by_output = show_stream_reasoning || has_stream_text;
    if (!preceded_by_output && !visible_indices.empty() && visible_indices.back() < all_items.size()) {
      const auto k = all_items[visible_indices.back()].kind;
      preceded_by_output = (k != ChatDisplayItem::Kind::User &&
                            k != ChatDisplayItem::Kind::Steering &&
                            k != ChatDisplayItem::Kind::TurnTrigger);
    }

    const el::Color deep_blue = ctrl->isDarkTheme() ? el::Color(0xFF7D9ADFu) : el::Color(0xFF345DBAu);
    const el::Color deep_hi = ctrl->isDarkTheme() ? el::Color(0xFF8ABCFDu) : el::Color(0xFF243D80u);
    const el::Color soft_divider = ctrl->isDarkTheme() ? el::Color(0x13FFFFFFu) : el::Color(0x0E000000u);
    const float running_top_gap = (show_stream_reasoning || has_stream_text) ? 8.f : 0.f;

    el::TransitionSpec div_ts;
    div_ts.mask = el::kTransOpacity;
    div_ts.durationMs = 160;
    div_ts.curve = el::Easing::EaseInOut;
    const float div_target = (preceded_by_output && !holding_only) ? 1.f : 0.f;

    auto drawRunningRow = [&]() {
      el::ui::Stack(
          el::Mod()
              .fillMaxWidth()
              .padding(0.f, running_top_gap, 0.f, 0.f)
              .alignItems(el::Align::Start)
              .opacity(holding_only ? 0.f : 1.f),
          [&]() {
            el::ui::Key(0x57B1u, [&]() {
              el::EmitSpec div_spec;
              div_spec.kind = el::ComponentKind::Box;
              div_spec.layout = el::LayoutKind::Stack;
              div_spec.hitTestable = false;
              div_spec.transition = div_ts;
              el::Emit(div_spec, el::Mod()
                                     .fillMaxWidth()
                                     .fixedHeight(0.5f)
                                     .background(soft_divider)
                                     .opacity(div_target));
            });
            el::ui::Key(0x57B2u, [&]() {
              el::ui::Row(
                  el::Mod()
                      .fillMaxWidth()
                      .padding(0.f, 8.f, 0.f, 0.f)
                      .fixedHeight(36.f + delta)
                      .gapSize(6.f)
                      .alignItems(el::Align::Center),
                  [&]() {
                    renderAnimatedRunningWhale(14.f + delta, deep_blue);
                    renderLiveDurationShimmer(anchor_ms, ctrl->isEnglish(), !holding_only,
                                              std::max(8.f, body_fs - 2.f), deep_blue, deep_hi);
                  });
            });
          });
    };

    if (preceded_by_steering) {
      el::ui::Key(0x57B3u, [&]() {
        renderPresenceFadeSlide(true, -12.f, el::Mod().fillMaxWidth(), drawRunningRow, 140, 100);
      });
    } else {
      el::ui::Key(0x57B4u, drawRunningRow);
    }

    // 4. 运行中 Steering 气泡即时回显（严格对齐原版 PendingSteeringBubble：紧贴 RunningStatus 下方 0px、无半透明闪变、支持纯附件与操作行）
    if (running_now) {
      el::ui::Key(0x57B5u, [&]() {
        const auto& qps = ctrl->queuedPrompts();
        const float col_w = resolveChatContentWidth(ctrl);
        const float max_bubble_w = std::min(col_w * 0.702f, resolveCenterPaneWidth(ctrl) * 0.82f);
        auto fmtBytes = [](int64_t bytes) -> std::wstring {
          if (bytes <= 0) return {};
          wchar_t buf[32]{};
          if (bytes < 1024) std::swprintf(buf, 32, L"%lld B", static_cast<long long>(bytes));
          else if (bytes < 1024 * 1024) std::swprintf(buf, 32, L"%.1f KB", static_cast<double>(bytes) / 1024.0);
          else std::swprintf(buf, 32, L"%.1f MB", static_cast<double>(bytes) / (1024.0 * 1024.0));
          return buf;
        };

        size_t steer_idx = 0;
        for (const auto& q : qps) {
          if (!q.steering) continue;
          const bool has_atts = !q.attachment_metas.empty();
          if (q.text.empty() && !has_atts) continue;
          const float top_gap = (steer_idx++ == 0) ? 0.f : 4.f;
          el::ui::Key(fnv1a64(q.id), [&]() {
            auto row_hover = el::ui::UseState(false);
            auto copied_until = el::ui::UseState<int64_t>(0);
            const bool hot = row_hover.get();
            const bool copied = (copied_until.get() > nowEpochMs());
            std::vector<std::wstring> image_paths;
            for (const auto& att : q.attachment_metas) {
              if (att.is_image && !att.local_path.empty()) image_paths.push_back(att.local_path);
            }
            auto preview_urls = el::ui::UseState(std::vector<std::wstring>{});
            if (preview_urls.peek() != image_paths) preview_urls.mutate() = image_paths;
            el::ui::Column(
                el::Mod().fillMaxWidth().padding(0.f, top_gap, 0.f, 0.f).gapSize(6.f).alignItems(el::Align::End),
                [row_hover](el::Event& ev) mutable {
                  if (ev.type == el::EventType::PointerEnter) row_hover.set(true);
                  else if (ev.type == el::EventType::PointerLeave) row_hover.set(false);
                  return false;
                },
                [&]() {
                  el::ui::Column(el::Mod().gapSize(8.f).alignItems(el::Align::End), [&]() {
                    if (has_atts) {
                      el::ui::Row(
                          el::Mod().maxSize(max_bubble_w, el::kInfinity).gapSize(8.f).wrapItems(true)
                              .justifyContent(el::Justify::End).alignItems(el::Align::Center),
                          [&]() {
                            const bool multi_att = (q.attachment_metas.size() > 1);
                            size_t img_idx = 0;
                            for (size_t i = 0; i < q.attachment_metas.size(); ++i) {
                              const auto& att = q.attachment_metas[i];
                              el::ui::Key(static_cast<uint64_t>(i + 1), [&]() {
                                if (att.is_image && !att.local_path.empty()) {
                                  renderUserMessageImage(
                                      ctrl, pal, {att.local_path, att.name, att.width, att.height},
                                      {multi_att, &preview_urls.peek(), img_idx++});
                                } else {
                                  const std::wstring fname =
                                      att.name.empty() ? std::wstring(ctrl->tr(L"文件", L"File")) : att.name;
                                  std::wstring ext = std::filesystem::path(fname).extension().wstring();
                                  if (!ext.empty() && ext.front() == L'.') ext.erase(ext.begin());
                                  for (wchar_t& ch : ext) ch = static_cast<wchar_t>(std::towupper(ch));
                                  const std::wstring btxt = fmtBytes(att.bytes);
                                  std::wstring meta = ext;
                                  if (!btxt.empty()) meta += (meta.empty() ? L"" : L" · ") + btxt;
                                  el::ui::Row(
                                      el::Mod().fixedWidth(240.f).fixedHeight(64.f).background(pal.bg_card_fill)
                                          .border(pal.border_card, 0.5f).radius(16.f).padding(12.f, 8.f).gapSize(10.f)
                                          .alignItems(el::Align::Center),
                                      [&]() {
                                        renderFileTypeBadge(fname, 28.f);
                                        el::ui::Column(el::Mod().growWeight(1.f).gapSize(2.f), [&]() {
                                          el::FontSpec nf = el::Tok::font(el::Tk::kFontBase);
                                          nf.size = 14.f;
                                          nf.weight = 500;
                                          el::ui::TextProps np{fname, el::Tk::kFontBase, el::Tk::kColorTextPrimary};
                                          np.fontSpec = &nf;
                                          np.maxLines = 1;
                                          np.ellipsis = true;
                                          el::ui::Text(np, el::Mod().fillMaxWidth());
                                          if (!meta.empty()) {
                                            el::FontSpec mf = el::Tok::font(el::Tk::kFontBase);
                                            mf.size = 12.f;
                                            el::ui::TextProps mp{meta, el::Tk::kFontBase, el::Tk::kColorTextPlaceholder};
                                            mp.fontSpec = &mf;
                                            el::ui::Text(mp);
                                          }
                                        });
                                      });
                                }
                              });
                            }
                          });
                    }

                    if (!q.text.empty()) {
                      const std::wstring display_txt = maskUserSecretsForDisplay(q.text);
                      el::ui::Box(
                          el::Mod()
                              .maxSize(max_bubble_w, el::kInfinity)
                              .background(pal.bg_user_bubble)
                              .radius(20.f)
                              .padding(16.f, 10.f),
                          [&]() {
                            el::FontSpec uf = el::Tok::font(el::Tk::kFontBase);
                            uf.size = body_fs;
                            uf.lineHeight = body_fs + 10.f;
                            el::ui::TextProps ut{display_txt, el::Tk::kFontBase, el::Tk::kColorTextPrimary};
                            ut.fontSpec = &uf;
                            ut.selectable = true;
                            el::ui::Text(ut);
                          });
                    }
                  });

                  // 保持与正式用户气泡一致的 24px 底部操作槽（悬停显现复制，认领落地时零高度跳动）
                  el::ui::Row(
                      el::Mod().fixedHeight(24.f).gapSize(4.f).alignItems(el::Align::Center)
                          .opacity(hot || copied ? 1.f : 0.f),
                      [&]() {
                        if (!q.text.empty()) {
                          renderDshTooltip(
                              copied ? ctrl->tr(L"已复制", L"Copied") : ctrl->tr(L"复制", L"Copy"),
                              el::Placement::BelowCenter,
                              [&]() {
                                renderSmallIconBtn(
                                    24.f,
                                    [&]() {
                                      if (copied) renderVecIcon(L"check", 12.f, pal.success);
                                      else renderDshIcon(DshIcon::Copy, 14.f, pal.text_tertiary);
                                    },
                                    [ctrl, txt = q.text, copied_until]() mutable {
                                      ctrl->copyToClipboard(txt);
                                      copied_until.set(nowEpochMs() + 1500);
                                      el::postDelayed(1.55, [copied_until]() mutable {
                                        if (copied_until.valid()) copied_until.set(0);
                                      });
                                    });
                              },
                              {}, 350);
                        }
                      });
                });
          });
        }
      });
    }
  });
}

}  // namespace dsh::ui
