#include "ui/views/chat/chat_views.h"

#include "base/time_utils.h"
#include "base/utf.h"
#include "plugin/services/action_cards_service.h"
#include "ui/model/secret_text_masker.h"
#include "ui/theme/dsh_icons.h"
#include "ui/theme/motion_primitives.h"
#include "ui/views/chat/action_card_view.h"
#include "ui/views/chat/chat_user_image.h"
#include "ui/views/chat/chat_context_view.h"
#include "ui/views/chat/chat_selection_index.h"
#include "ui/views/chat/chat_turn_tail_view.h"
#include "ui/views/chat/user_skill_tokens.h"
#include "ui/views/plugins/plugins_views.h"
#include "ui/widgets/native_file_drag.h"
#include "ui/widgets/view_common.h"

#include <algorithm>
#include <cmath>
#include <cwchar>
#include <cwctype>
#include <filesystem>
#include <string>
#include <vector>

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

std::wstring formatBytesCompact(int64_t bytes) {
  if (bytes <= 0) return {};
  wchar_t buf[48]{};
  if (bytes < 1024) {
    std::swprintf(buf, 48, L"%lld B", static_cast<long long>(bytes));
  } else if (bytes < 1024 * 1024) {
    std::swprintf(buf, 48, L"%.1f KB", static_cast<double>(bytes) / 1024.0);
  } else {
    std::swprintf(buf, 48, L"%.1f MB", static_cast<double>(bytes) / (1024.0 * 1024.0));
  }
  return buf;
}

// 简写 Token 数量：>=100 取整并省略尾部 .0（如 517K / 12K / 4.2K）
std::wstring formatTokensShort(int64_t tok) {
  if (tok < 1000) return std::to_wstring(tok);
  auto fmtScaled = [](int64_t val, int64_t unit, const wchar_t* suf) -> std::wstring {
    const double scaled = static_cast<double>(val) / static_cast<double>(unit);
    if (scaled >= 99.95) {
      return std::to_wstring(static_cast<int64_t>(std::llround(scaled))) + suf;
    }
    const int64_t tenths = static_cast<int64_t>(std::llround(scaled * 10.0));
    if (tenths % 10 == 0) return std::to_wstring(tenths / 10) + suf;
    return std::to_wstring(tenths / 10) + L"." + std::to_wstring(tenths % 10) + suf;
  };
  if (tok < 1'000'000) return fmtScaled(tok, 1000, L"K");
  return fmtScaled(tok, 1'000'000, L"M");
}

void emitChatText(std::wstring_view text, float size, el::TokenId color_tok, int weight = 400,
                  bool mono = false, bool one_line = false, bool selectable = false, el::Modifier mod = {},
                  float line_height = 0.f, ChatTextQuoteMeta quote_meta = {}) {
  const el::TokenId ftok = mono ? el::Tk::kFontMono : el::Tk::kFontBase;
  el::FontSpec f = el::Tok::font(ftok);
  f.size = size;
  f.weight = weight;
  if (line_height > 0.f) f.lineHeight = line_height;
  el::ui::TextProps tp{text, ftok, color_tok};
  tp.fontSpec = &f;
  tp.selectable = selectable;
  if (one_line) { tp.maxLines = 1; tp.ellipsis = true; }
  if (quote_meta.enabled && selectable) {
    // 外层盒持有稳定 NodeRef，供选区索引查询该文本块的真实窗口矩形。
    el::NodeRef node = el::ui::Box(std::move(mod), [&]() { el::ui::Text(tp); });
    registerChatTextSelectionSite(std::move(quote_meta), node, text);
    return;
  }
  el::ui::Text(tp, std::move(mod));
}

// 统一带 1.5s 对勾反馈的复制图标钮（用户消息与 TurnTail 共用）
void renderMessageCopyBtn(const std::shared_ptr<AppController>& ctrl,
                          const DshPalette& pal,
                          float box_sz,
                          float icon_sz,
                          std::wstring_view tip,
                          std::function<std::wstring()> get_text) {
  auto copied_until = el::ui::UseState<int64_t>(0);
  const bool done = (copied_until.get() > nowEpochMs());
  renderDshTooltip(
      done ? ctrl->tr(L"已复制", L"Copied") : tip,
      el::Placement::BelowCenter,
      [&]() {
        renderSmallIconBtn(
            box_sz,
            [&]() {
              if (done) renderVecIcon(L"check", icon_sz - 2.f, pal.success);
              else renderDshIcon(DshIcon::Copy, icon_sz, pal.text_tertiary);
            },
            [ctrl, copied_until, fn = std::move(get_text)]() mutable {
              const std::wstring txt = fn ? fn() : std::wstring{};
              if (txt.empty()) return;
              ctrl->copyToClipboard(txt);
              copied_until.set(nowEpochMs() + 1500);
              el::postDelayed(1.55, [copied_until]() mutable {
                if (copied_until.valid()) copied_until.set(0);
              });
            });
      },
      {}, 350);
}

// 用户/引导消息气泡（70.2%/82% 宽上限、多图灯箱与换行附件、无额外引导边框、仅末条用户消息常显时间）
void renderUserOrSteeringItem(const std::shared_ptr<AppController>& ctrl,
                              const ChatDisplayItem& item,
                              const DshPalette& pal,
                              float body_fs,
                              float content_w) {
  auto row_hover = el::ui::UseState(false);
  auto reveal_secrets = el::ui::UseState(false);
  const bool hot = row_hover.get();
  const float delta = body_fs - 14.f;
  const float secondary_fs = resolveSecondaryFontSize(body_fs);
  const float bubble_max_w = std::min(content_w * 0.702f, resolveCenterPaneWidth(ctrl) * 0.82f);

  uint64_t last_user_id = 0;
  for (auto it = ctrl->activeItems().rbegin(); it != ctrl->activeItems().rend(); ++it) {
    if (it->kind == ChatDisplayItem::Kind::User || it->kind == ChatDisplayItem::Kind::Steering) {
      last_user_id = it->stable_id;
      break;
    }
  }
  const bool is_latest_user = (last_user_id == item.stable_id);

  std::vector<std::wstring> image_urls;
  for (const auto& att : item.attachments) {
    if (att.type == UserAttachmentItem::Type::Image) {
      std::wstring p = ctrl->resolveAttachmentImagePath(att.attachment_id);
      if (!p.empty()) image_urls.push_back(std::move(p));
    }
  }
  auto preview_urls = el::ui::UseState(std::vector<std::wstring>{});
  if (preview_urls.peek() != image_urls) {
    preview_urls.mutate() = image_urls;
  }

  el::ui::Column(
      el::Mod().fillMaxWidth().gapSize(6.f).alignItems(el::Align::End),
      [row_hover](el::Event& ev) mutable {
        if (ev.type == el::EventType::PointerEnter) row_hover.set(true);
        else if (ev.type == el::EventType::PointerLeave) row_hover.set(false);
        return false;
      },
      [&]() {
        el::ui::Column(el::Mod().gapSize(8.f).alignItems(el::Align::End), [&]() {
          // 多模态附件区（支持换行，图片缩略图点击弹灯箱 + 通用文件卡片）
          if (!item.attachments.empty()) {
            el::ui::Row(
                el::Mod().maxSize(bubble_max_w, el::kInfinity).gapSize(8.f).wrapItems(true)
                    .justifyContent(el::Justify::End).alignItems(el::Align::Center),
                [&]() {
                  size_t img_idx = 0;
                  for (size_t i = 0; i < item.attachments.size(); ++i) {
                    const auto& att = item.attachments[i];
                    el::ui::Key(static_cast<uint64_t>(i + 1), [&]() {
                      if (att.type == UserAttachmentItem::Type::Image) {
                        const std::wstring local_p = ctrl->resolveAttachmentImagePath(att.attachment_id);
                        if (!local_p.empty()) {
                          const bool multi_img = (item.attachments.size() > 1);
                          renderUserMessageImage(
                              ctrl, pal, {local_p, att.file_name, att.image_width, att.image_height},
                              {multi_img, &preview_urls.peek(), img_idx++});
                        }
                      } else {
                        std::wstring ext = std::filesystem::path(att.file_name).extension().wstring();
                        if (!ext.empty() && ext.front() == L'.') ext.erase(ext.begin());
                        for (wchar_t& ch : ext) ch = static_cast<wchar_t>(std::towupper(ch));
                        const std::wstring btxt = formatBytesCompact(att.bytes);
                        std::wstring meta = ext;
                        if (!btxt.empty()) meta += (meta.empty() ? L"" : L" · ") + btxt;

                        const std::wstring local_att = ctrl->resolveAttachmentImagePath(att.attachment_id);
                        auto att_armed = el::ui::UseState(false);
                        auto att_press = el::ui::UseState(el::Point{});
                        el::ui::Row(
                            el::Mod().fixedWidth(240.f).fixedHeight(64.f).background(pal.bg_card_fill)
                                .border(pal.border_card, 0.5f).radius(16.f).padding(12.f, 8.f).gapSize(10.f)
                                .alignItems(el::Align::Center)
                                .cursorShape(local_att.empty() ? el::CursorShape::Arrow : el::CursorShape::Hand),
                            [local_att, fname = att.file_name, att_armed, att_press](el::Event& ev) mutable {
                              if (local_att.empty()) return false;
                              if (ev.type == el::EventType::PointerDown && ev.button == 0) {
                                att_press.set(ev.pos);
                                att_armed.set(true);
                                return true;
                              }
                              if (ev.type == el::EventType::PointerMove && att_armed.peek()) {
                                const el::Point p0 = att_press.peek();
                                if (exceedsSystemDragThreshold(ev.pos.x - p0.x, ev.pos.y - p0.y)) {
                                  att_armed.set(false);
                                  (void)startNativeFileDrag(local_att, fname);
                                  return true;
                                }
                              }
                              if (ev.type == el::EventType::PointerUp && ev.button == 0) {
                                att_armed.set(false);
                              }
                              return false;
                            },
                            [&]() {
                              renderFileTypeBadge(att.file_name, 28.f);
                              el::ui::Column(el::Mod().growWeight(1.f).gapSize(2.f), [&]() {
                                emitChatText(att.file_name, 14.f, el::Tk::kColorTextPrimary, 500, false, true, false, el::Mod().fillMaxWidth());
                                if (!meta.empty()) emitChatText(meta, 12.f, el::Tk::kColorTextPlaceholder);
                              });
                            });
                      }
                    });
                  }
                });
          }

          // 文本与前置引用块气泡（自适应内容宽度，上限 70.2%/82%，User 与 Steering 视觉完全统一）
          if (!item.body.empty() || !item.quoted_text.empty()) {
            const float bubble_inner_max_w = std::max(40.f, bubble_max_w - 32.f);
            el::ui::Column(
                el::Mod().maxSize(bubble_max_w, el::kInfinity).alignItems(el::Align::Start)
                    .background(pal.bg_user_bubble)
                    .radius(20.f).padding(16.f, 10.f).gapSize(8.f),
                [&]() {
                  if (!item.quoted_text.empty()) {
                    el::ui::Key(0x71756F7465ULL, [&]() {
                      const std::wstring masked_quote = maskUserSecretsForDisplay(item.quoted_text);
                      std::wstring single_line_quote;
                      single_line_quote.reserve(masked_quote.size());
                      bool prev_sp = false;
                      for (wchar_t ch : masked_quote) {
                        if (ch == L'\r' || ch == L'\n' || ch == L'\t' || ch == L' ') {
                          if (!prev_sp && !single_line_quote.empty()) single_line_quote.push_back(L' ');
                          prev_sp = true;
                        } else {
                          single_line_quote.push_back(ch);
                          prev_sp = false;
                        }
                      }
                      el::ui::PopoverProps qp;
                      qp.trigger = el::ui::PopoverTrigger::Hover;
                      qp.placement = el::Placement::AboveStart;
                      qp.showArrow = false;
                      qp.menuSurface = true;
                      qp.paddingX = 12.f;
                      qp.paddingY = 10.f;
                      qp.anchorMargin = 6.f;
                      qp.width = std::min(360.f, bubble_max_w);
                      el::ui::Popover(
                          qp,
                          [&]() {
                            el::ui::Row(
                                el::Mod().maxSize(bubble_inner_max_w, 30.f).alignItems(el::Align::Center)
                                    .background(pal.bg_canvas.withAlpha(0.45f)).radius(8.f).padding(8.f, 4.f).gapSize(6.f),
                                [&]() {
                                  el::ui::Box(el::Mod().fixedWidth(2.5f).fixedHeight(14.f).background(pal.accent).radius(1.5f));
                                  emitChatText(single_line_quote, std::max(12.f, body_fs - 1.5f),
                                               el::Tk::kColorTextSecondary, 400, false, true, false,
                                               el::Mod().maxSize(std::max(40.f, bubble_inner_max_w - 26.f), 20.f));
                                });
                          },
                          [&]() {
                            (void)renderBoundedScrollContainer(
                                220.f, false, el::Color(0u), 0.f, 0.f, 0.f,
                                [&]() {
                                  emitChatText(masked_quote, 12.5f, el::Tk::kColorTextSecondary, 400,
                                               false, false, true, el::Mod().fillMaxWidth(), 19.f);
                                });
                          });
                    });
                  }
                  if (!item.body.empty()) {
                    const bool has_secret = containsLikelySecret(item.body);
                    const std::wstring display_body =
                        (has_secret && !reveal_secrets.get())
                            ? maskUserSecretsForDisplay(item.body)
                            : item.body;
                    const float body_lh = 22.f + (body_fs - 14.f);
                    const auto body_spans = splitUserSkillTokens(display_body, item.skill_names, pal.accent);
                    if (!body_spans.empty()) {
                      el::FontSpec rf = el::Tok::font(el::Tk::kFontBase);
                      rf.size = body_fs;
                      rf.weight = 400;
                      rf.lineHeight = body_lh;
                      el::ui::RichTextProps rp;
                      rp.spans = &body_spans;
                      rp.fontSpec = &rf;
                      rp.defaultColor = el::Tk::kColorTextPrimary;
                      rp.wrap = true;
                      rp.selectable = true;
                      rp.onLinkClick = [ctrl](std::wstring_view name) { ctrl->openSkillInDock(name); };
                      rp.onSelectionChange = makeChatRichTextSelectionHandler(
                          ctrl, ChatRichTextSelectionSite{
                                    .key = L"user-richtext:" + std::to_wstring(item.stable_id),
                                    .kind = QuoteSourceKind::UserBubble,
                                    .turn_key = std::to_wstring(item.turn),
                                    .message_id = L"user-richtext:" + std::to_wstring(item.stable_id),
                                    .streaming = false,
                                    .settled = true,
                                });
                      el::ui::RichText(rp, el::Mod().maxSize(bubble_inner_max_w, el::kInfinity));
                    } else {
                      ChatTextQuoteMeta quote_meta;
                      quote_meta.enabled = true;
                      quote_meta.site_id = L"user:" + std::to_wstring(item.stable_id);
                      quote_meta.kind = QuoteSourceKind::UserBubble;
                      quote_meta.turn_key = std::to_wstring(item.turn);
                      quote_meta.message_id = quote_meta.site_id;
                      emitChatText(display_body, body_fs, el::Tk::kColorTextPrimary, 400, false, false, true,
                                   el::Mod().maxSize(bubble_inner_max_w, el::kInfinity), body_lh, std::move(quote_meta));
                    }

                    // 解析显示正文中的内联 @file / @folder 引用（尊重脱敏正文，允许中文/标点紧邻，过滤非路径版本串，并独立 Key 隔离右键菜单）
                    std::vector<std::wstring> inline_refs;
                    auto isAsciiWordChar = [](wchar_t ch) {
                      return (ch >= L'a' && ch <= L'z') || (ch >= L'A' && ch <= L'Z') ||
                             (ch >= L'0' && ch <= L'9') || ch == L'_';
                    };
                    auto looksLikePathRef = [](const std::wstring& tok) {
                      if (tok.empty() || tok.starts_with(L"session:")) return false;
                      if (tok.find(L'/') != std::wstring::npos || tok.find(L'\\') != std::wstring::npos) {
                        // 排除 @scope/pkg 类纯双段短名若不含扩展名且不以 / 结尾？允许含斜杠相对路径（排除 URL）
                        return !tok.starts_with(L"//");
                      }
                      const size_t dot = tok.rfind(L'.');
                      if (dot == std::wstring::npos || dot == 0 || dot + 1 >= tok.size()) return false;
                      // 排除 @v1.2.3 等纯数字版本号
                      bool ext_all_digits = true;
                      for (size_t k = dot + 1; k < tok.size(); ++k) {
                        if (!std::iswdigit(tok[k])) { ext_all_digits = false; break; }
                      }
                      return !ext_all_digits && (tok.size() - dot - 1) <= 10;
                    };
                    for (size_t i = 0; i < display_body.size(); ++i) {
                      if (display_body[i] != L'@') continue;
                      if (i > 0 && isAsciiWordChar(display_body[i - 1])) continue;
                      size_t j = i + 1;
                      std::wstring tok;
                      if (j < display_body.size() && display_body[j] == L'"') {
                        ++j;
                        const size_t close_q = display_body.find(L'"', j);
                        if (close_q != std::wstring::npos) {
                          tok = display_body.substr(j, close_q - j);
                          i = close_q;
                        }
                      } else {
                        while (j < display_body.size() && !std::iswspace(display_body[j]) &&
                               display_body[j] != L')' && display_body[j] != L'）' &&
                               display_body[j] != L']' && display_body[j] != L'】') {
                          ++j;
                        }
                        tok = display_body.substr(i + 1, j - (i + 1));
                        while (!tok.empty() && (tok.back() == L',' || tok.back() == L'.' || tok.back() == L';' ||
                                                tok.back() == L'，' || tok.back() == L'。' || tok.back() == L'、')) {
                          tok.pop_back();
                        }
                        i = j;
                      }
                      if (!looksLikePathRef(tok)) continue;
                      if (std::find(inline_refs.begin(), inline_refs.end(), tok) == inline_refs.end()) {
                        inline_refs.push_back(std::move(tok));
                      }
                    }
                    el::ui::Key(0x7572656673ULL, [&]() {
                      if (!inline_refs.empty()) {
                        el::ui::Row(
                            el::Mod().maxSize(bubble_inner_max_w, 160.f).gapSize(6.f).wrapItems(true)
                                .alignItems(el::Align::Center),
                            [&]() {
                              for (size_t ri = 0; ri < inline_refs.size(); ++ri) {
                                const auto& ref_p = inline_refs[ri];
                                const bool is_dir = (!ref_p.empty() && (ref_p.back() == L'/' || ref_p.back() == L'\\'));
                                renderPathContextMenu(
                                    0x7572637478ULL ^ fnv1a64(utf::wideToUtf8(ref_p)) ^ ri,
                                    ctrl, ref_p, is_dir, [&]() {
                                      renderHoverSurface(
                                          el::LayoutKind::Row,
                                          el::Mod().fixedHeight(22.f).padding(7.f, 0.f).gapSize(4.f)
                                              .alignItems(el::Align::Center).cursorShape(el::CursorShape::Hand),
                                          pal.accent.withAlpha(0.10f), pal.accent.withAlpha(0.18f), 8.f,
                                          pal.accent.withAlpha(0.24f), 0.5f,
                                          el::ui::makeActivatableHandler([ctrl, ref_p]() {
                                            ctrl->openWorkspaceFileInDock(ref_p);
                                          }),
                                          [&]() {
                                            renderDshIcon(is_dir ? DshIcon::FolderOutline : DshIcon::FileText, 12.f, pal.accent);
                                            emitChatText(ref_p, 12.f, el::Tk::kColorPrimary, 500, false, true, false,
                                                         el::Mod().maxSize(220.f, 18.f));
                                          },
                                          pal.accent.withAlpha(0.24f), true);
                                    });
                              }
                            });
                      }
                    });
                    if (has_secret) {
                      const bool rev = reveal_secrets.get();
                      renderHoverSurface(
                          el::LayoutKind::Row,
                          el::Mod().fixedHeight(22.f).padding(8.f, 0.f).gapSize(5.f)
                              .alignItems(el::Align::Center).cursorShape(el::CursorShape::Hand),
                          pal.bg_canvas.withAlpha(0.55f), pal.bg_hover, 999.f, pal.border_hairline, 0.5f,
                          [reveal_secrets](el::Event& ev) mutable {
                            if (ev.type == el::EventType::PointerDown && ev.button == 0) {
                              reveal_secrets.set(!reveal_secrets.peek());
                              ev.stop();
                              return true;
                            }
                            return false;
                          },
                          [&]() {
                            renderDshIcon(rev ? DshIcon::EyeOff : DshIcon::Eye, 12.f, pal.text_secondary);
                            emitChatText(rev ? ctrl->tr(L"隐藏敏感凭证", L"Mask secret")
                                             : ctrl->tr(L"显示敏感凭证", L"Reveal secret"),
                                         11.5f, el::Tk::kColorTextSecondary, 500);
                          });
                    }
                  }
                });
          }

          // 会话引用副标题
          if (!item.reference_labels.empty()) {
            std::wstring joined;
            const std::wstring_view sep = ctrl->isEnglish() ? L", " : L"、";
            for (size_t i = 0; i < item.reference_labels.size(); ++i) {
              if (i > 0) joined += sep;
              joined += item.reference_labels[i];
            }
            const std::wstring ref_cap = std::wstring(ctrl->tr(L"引用会话 · ", L"Referenced · ")) + joined;
            emitChatText(ref_cap, 12.f, el::Tk::kColorTextPlaceholder, 400, false, true, false,
                         el::Mod().maxSize(bubble_max_w, 20.f));
          }
        });

        // 仅最后一条用户消息常显复制钮与时间，其余历史用户消息采用节点级零重组透明度过渡渐显
        const float btn_sz = 28.f + delta;
        const bool show_actions = is_latest_user || hot;
        el::EmitSpec act_row;
        act_row.kind = el::ComponentKind::Box;
        act_row.layout = el::LayoutKind::Row;
        act_row.hitTestable = false;
        act_row.inert = !show_actions;
        act_row.transition.mask = el::kTransOpacity;
        act_row.transition.durationMs = 95;
        el::Emit(
            act_row,
            el::Mod().fixedHeight(btn_sz).gapSize(8.f).alignItems(el::Align::Center)
                .opacity(show_actions ? 1.f : 0.f),
            [&]() {
              if (!item.timestamp_label.empty()) {
                emitChatText(item.timestamp_label, secondary_fs, el::Tk::kColorTextPlaceholder, 400, false, false, false,
                             el::Mod().padding(0.f, 0.f, item.body.empty() ? 0.f : 12.f, 0.f));
              }
              if (!item.body.empty()) {
                renderMessageCopyBtn(ctrl, pal, btn_sz, 15.f + delta * 0.5f, ctrl->tr(L"复制消息", L"Copy message"),
                                     [txt = item.body]() { return txt; });
              }
            });
      });
}

}  // namespace

void renderChatItem(const std::shared_ptr<AppController>& ctrl,
                    const ChatDisplayItem& item,
                    const DshPalette& pal,
                    bool ignore_fold_guard) {
  if (!ignore_fold_guard && ctrl->isItemHiddenByFold(item)) {
    return;
  }

  const float body_fs = ctrl->resolvedBodyFontSize();
  const float secondary_fs = resolveSecondaryFontSize(body_fs);
  const float content_w = resolveChatContentWidth(ctrl);

  const bool is_focused = (ctrl->focusedChatNodeId() != 0 && ctrl->focusedChatNodeId() == item.stable_id);

  el::ui::Key(item.stable_id, [&]() {
    auto emitInner = [&]() {
    switch (item.kind) {
      case ChatDisplayItem::Kind::Divider: {
        el::ui::Row(
            el::Mod().fillMaxWidth().padding(0.f, 2.f, 0.f, 16.f).gapSize(10.f).alignItems(el::Align::Center),
            [&]() {
              el::ui::Box(el::Mod().growWeight(1.f).fixedHeight(0.5f).background(pal.border_hairline));
              renderDshIcon(DshIcon::GitFork, 13.5f, pal.text_tertiary);
              el::FontSpec df = el::Tok::font(el::Tk::kFontBase);
              df.size = secondary_fs;
              el::ui::TextProps dp{item.title, el::Tk::kFontBase, el::Tk::kColorTextPlaceholder};
              dp.fontSpec = &df;
              el::ui::Text(dp);
              el::ui::Box(el::Mod().growWeight(1.f).fixedHeight(0.5f).background(pal.border_hairline));
            });
        break;
      }

      case ChatDisplayItem::Kind::TurnTrigger: {
        const std::wstring& k = item.tool_name;
        const bool is_continuation = (k == L"continue" || k == L"continuation" || k == L"retry");
        // 无正文的继续/重试唤醒渲染为单行轻量回执（无时间戳、圆形播放图标）
        if (is_continuation && item.body.empty()) {
          el::ui::Row(
              el::Mod().fillMaxWidth().padding(4.f, 4.f).gapSize(6.f).alignItems(el::Align::Center),
              [&]() {
                renderDshIcon(DshIcon::PlayTriangle, 14.f, pal.text_tertiary);
                emitChatText(ctrl->tr(L"已请求继续生成", L"Requested continuation"),
                             secondary_fs, el::Tk::kColorTextPlaceholder);
              });
          break;
        }

        auto trig_open = el::ui::UseState(false);
        const bool open = trig_open.get();
        DshIcon trig_ic = is_continuation ? DshIcon::PlayTriangle : DshIcon::CordisPlugin;
        if (k == L"schedule") trig_ic = DshIcon::CalendarClock;
        else if (k == L"job" || k == L"tool-jobs") trig_ic = DshIcon::QueueChat;
        else if (k == L"request") trig_ic = DshIcon::ContextInjection;
        else if (k == L"agent" || k == L"agent-message") trig_ic = DshIcon::PaperPlane;
        else if (k == L"team" || k == L"team-message") trig_ic = DshIcon::BotPreset;
        else if (k == L"subagent" || k == L"subagent-settled" || k == L"subagent-notification") trig_ic = DshIcon::UsersOutline;
        else if (k == L"plugin" || k == L"cordis-host-runner") trig_ic = DshIcon::CordisPlugin;
        else if (k == L"goal") trig_ic = DshIcon::GoalTarget;
        else if (k == L"github") trig_ic = DshIcon::GitFork;
        else if (k == L"webhook") trig_ic = DshIcon::GlobeBrowser;

        // 轮次触发卡片：20px 圆角整卡悬停反馈、中性灰标题、折叠时不预览正文、向下旋转展开箭头
        auto card_hover = el::ui::UseState(false);
        const bool can_toggle = !item.body.empty();
        const el::Color card_bg = (can_toggle && card_hover.get()) ? pal.bg_hover : pal.bg_subtle;
        el::ui::Column(
            el::Mod().fillMaxWidth().background(card_bg).border(pal.border_l1, 0.5f).radius(20.f).padding(8.f, 4.f).gapSize(4.f),
            [card_hover](el::Event& ev) mutable {
              if (ev.type == el::EventType::PointerEnter) card_hover.set(true);
              else if (ev.type == el::EventType::PointerLeave) card_hover.set(false);
              return false;
            },
            [&]() {
              el::ui::Row(
                  el::Mod().fillMaxWidth().padding(8.f, 6.f).gapSize(8.f).alignItems(el::Align::Center)
                      .cursorShape(can_toggle ? el::CursorShape::Hand : el::CursorShape::Arrow),
                  can_toggle
                      ? el::ui::makeClickHandler([trig_open]() mutable { trig_open.set(!trig_open.peek()); })
                      : el::EventFn{},
                  [&]() {
                    renderDshIcon(trig_ic, 14.f, pal.text_tertiary);
                    emitChatText(item.title, secondary_fs, el::Tk::kColorTextPlaceholder, 400);
                    el::ui::Box(el::Mod().growWeight(1.f));
                    if (!is_continuation && !item.timestamp_label.empty()) {
                      emitChatText(item.timestamp_label, 11.5f, el::Tk::kColorTextPlaceholder);
                    }
                    if (can_toggle) {
                      renderSpringChevron(open, 11.f, pal.text_tertiary, false);
                    }
                  });

              if (!item.body.empty()) {
                renderAnimatedDisclosure(open, [&]() {
                  el::ui::Column(el::Mod().fillMaxWidth().padding(28.f, 2.f, 8.f, 6.f).gapSize(6.f), [&]() {
                    emitChatText(ctrl->tr(L"这条通知触发了本轮回复。", L"This notification triggered this turn."),
                                 11.5f, el::Tk::kColorTextPlaceholder);
                    if (!item.trigger_sender_session_id.empty()) {
                      emitChatText(std::wstring(ctrl->tr(L"来源会话：", L"From session: ")) +
                                       utf::utf8ToWide(item.trigger_sender_session_id),
                                   11.5f, el::Tk::kColorTextPlaceholder);
                    }
                    (void)renderBoundedScrollContainer(
                        240.f, false, pal.bg_canvas, 0.f, 0.f, 0.f,
                        [&]() {
                          ChatTextQuoteMeta quote_meta;
                          quote_meta.enabled = true;
                          quote_meta.site_id = L"detail:trigger:" + std::to_wstring(item.stable_id);
                          quote_meta.kind = QuoteSourceKind::Detail;
                          quote_meta.turn_key = std::to_wstring(item.turn);
                          quote_meta.message_id = quote_meta.site_id;
                          emitChatText(item.body, 12.5f, el::Tk::kColorTextRegular, 400, false, false, true,
                                       el::Mod().fillMaxWidth(), 0.f, std::move(quote_meta));
                        });
                  });
                });
              }
            });
        break;
      }

      case ChatDisplayItem::Kind::Compaction: {
        // 压缩节点行：与步骤行共用 24+delta 高度与 16+delta 前导盒，无多余水平缩进
        const float delta = body_fs - 14.f;
        const float ic_sz = 14.f + delta;
        const float lead_box = 16.f + delta;
        const float row_lh = 24.f + delta;
        auto emitCompText = [&](std::wstring_view txt, el::TokenId tok, bool one_line = false, el::Modifier m = {}) {
          el::FontSpec f = el::Tok::font(el::Tk::kFontBase);
          f.size = secondary_fs;
          f.weight = 400;
          f.lineHeight = row_lh;
          el::ui::TextProps tp{txt, el::Tk::kFontBase, tok};
          tp.fontSpec = &f;
          if (one_line) { tp.maxLines = 1; tp.ellipsis = true; }
          el::ui::Text(tp, std::move(m));
        };
        if (!item.tool_done && !item.is_error) {
          el::ui::Key(0xC0A1u, [&]() {
            el::ui::Row(
                el::Mod().fillMaxWidth().fixedHeight(row_lh).gapSize(6.f).alignItems(el::Align::Center),
                [&]() {
                  el::ui::Box(
                      el::Mod().fixedWidth(lead_box).fixedHeight(lead_box)
                          .alignItems(el::Align::Center).justifyContent(el::Justify::Center),
                      [&]() { renderDshIcon(DshIcon::TerminalPrompt, ic_sz, pal.text_tertiary); });
                  emitCompText(ctrl->tr(L"压缩上下文", L"compact"), el::Tk::kColorTextPlaceholder);
                  el::ui::Box(el::Mod().padding(2.f, 0.f), [&]() {
                    el::ui::Box(el::Mod().fixedWidth(2.f).fixedHeight(2.f).radius(1.f).background(pal.text_muted));
                  });
                  el::ui::TextShimmerProps sp;
                  sp.text = ctrl->tr(L"正在压缩…", L"Compacting…");
                  sp.fontSize = secondary_fs;
                  sp.weight = 400;
                  sp.baseColor = pal.text_tertiary;
                  sp.highlightColor = subtleShimmerHighlight(pal.text_tertiary, ctrl->isDarkTheme());
                  sp.active = true;
                  el::ui::TextShimmer(sp);
                });
          });
          break;
        }

        el::ui::Key(0xC0A2u, [&]() {
          auto cmp_hover = el::ui::UseState(false);
          const bool hot = cmp_hover.get();
          const bool can_open = !item.compaction_summary_utf8.empty();
          renderDshTooltip(
              can_open ? ctrl->tr(L"查看上下文压缩摘要", L"Open summary") : std::wstring_view{},
              el::Placement::AboveCenter,
              [&]() {
                renderHoverSurface(
                    el::LayoutKind::Row,
                    el::Mod().fillMaxWidth().fixedHeight(row_lh).gapSize(6.f).alignItems(el::Align::Center)
                        .cursorShape(can_open ? el::CursorShape::Hand : el::CursorShape::Arrow),
                    el::Color(0u), can_open ? pal.bg_hover : el::Color(0u), 8.f, el::Color(0u), 0.f,
                    [ctrl, item, cmp_hover, can_open](el::Event& ev) mutable {
                      if (ev.type == el::EventType::PointerEnter) cmp_hover.set(true);
                      else if (ev.type == el::EventType::PointerLeave) cmp_hover.set(false);
                      else if (ev.type == el::EventType::PointerDown && ev.button == 0) {
                        if (can_open) ctrl->openCompactionInDock(item);
                        return true;
                      }
                      return false;
                    },
                    [&]() {
                      const el::Color ic_col = item.is_error ? pal.danger : (hot ? pal.text_secondary : pal.text_tertiary);
                      renderCrossFadeIconChevron(hot && can_open, false, DshIcon::TerminalPrompt, ic_sz, ic_col, ic_col, true);
                      const auto title_tok = item.is_error
                                                 ? el::Tk::kColorDanger
                                                 : (hot ? el::Tk::kColorTextSecondary : el::Tk::kColorTextPlaceholder);
                      emitCompText(item.title, title_tok);
                      if (item.is_error && !item.body.empty()) {
                        el::ui::Box(el::Mod().padding(2.f, 0.f), [&]() {
                          el::ui::Box(el::Mod().fixedWidth(2.f).fixedHeight(2.f).radius(1.f).background(pal.danger));
                        });
                        emitCompText(item.body, el::Tk::kColorDanger, true, el::Mod().growWeight(1.f));
                      } else if (!item.is_error) {
                        el::ui::Box(el::Mod().padding(2.f, 0.f), [&]() {
                          el::ui::Box(el::Mod().fixedWidth(2.f).fixedHeight(2.f).radius(1.f).background(pal.text_muted));
                        });
                        std::wstring detail;
                        if (item.shadowed_event_count > 0) {
                          if (ctrl->isEnglish()) {
                            detail = L"Compacted " + std::to_wstring(item.shadowed_event_count) + L" history items";
                            if (item.shadowed_tokens > 0) {
                              detail += L" (~" + formatTokensShort(item.shadowed_tokens) + L" tokens)";
                            }
                          } else {
                            detail = L"已压缩 " + std::to_wstring(item.shadowed_event_count) + L" 条历史记录";
                            if (item.shadowed_tokens > 0) {
                              detail += L"（约 " + formatTokensShort(item.shadowed_tokens) + L" tokens）";
                            }
                          }
                        } else {
                          detail = std::wstring(ctrl->tr(L"较早的历史已压缩为摘要",
                                                         L"Earlier history was compacted into a summary"));
                        }
                        emitCompText(detail, title_tok, true, el::Mod().growWeight(1.f));
                      }
                    });
              },
              {}, 350, !can_open);
        });
        break;
      }

      case ChatDisplayItem::Kind::Command: {
        // 指令执行行：与步骤链一致的 24+delta 扁平 DisclosureRow，展开后显示命令结果
        auto cmd_open = el::ui::UseState(false);
        auto cmd_hover = el::ui::UseState(false);
        const bool can_expand = !item.body.empty();
        const bool open = can_expand && cmd_open.get();
        const bool hot = cmd_hover.get();
        const float delta = body_fs - 14.f;
        const float ic_sz = 14.f + delta;
        const float row_lh = 24.f + delta;
        const bool cmd_running = !item.tool_done && !item.interrupted && ctrl->isAgentRunning();
        const el::Color ic_col = item.is_error
                                     ? pal.danger
                                     : (cmd_running ? pal.accent : (hot ? pal.text_secondary : pal.text_tertiary));
        const auto txt_tok = item.is_error
                                 ? el::Tk::kColorDanger
                                 : (hot ? el::Tk::kColorTextSecondary : el::Tk::kColorTextPlaceholder);

        el::ui::Column(el::Mod().fillMaxWidth().gapSize(4.f), [&]() {
          el::ui::Row(
              el::Mod().fillMaxWidth().fixedHeight(row_lh).gapSize(6.f).alignItems(el::Align::Center)
                  .cursorShape(can_expand ? el::CursorShape::Hand : el::CursorShape::Arrow),
              [cmd_hover, cmd_open, can_expand](el::Event& ev) mutable {
                if (ev.type == el::EventType::PointerEnter) cmd_hover.set(true);
                else if (ev.type == el::EventType::PointerLeave) cmd_hover.set(false);
                else if (can_expand && ev.type == el::EventType::PointerDown && ev.button == 0) {
                  cmd_open.set(!cmd_open.peek());
                  ev.stop();
                  return true;
                }
                return false;
              },
              [&]() {
                renderCrossFadeIconChevron(can_expand && (hot || open), open, DshIcon::TerminalPrompt,
                                           ic_sz, ic_col, ic_col, false);
                emitChatText(item.title, secondary_fs, txt_tok, 400, false, false, false, {}, row_lh);
                if (!item.tool_summary.empty()) {
                  el::ui::Box(el::Mod().padding(2.f, 0.f), [&]() {
                    el::ui::Box(el::Mod().fixedWidth(2.f).fixedHeight(2.f).radius(1.f).background(pal.text_muted));
                  });
                  emitChatText(item.tool_summary, secondary_fs, txt_tok, 400, false, true, false,
                               el::Mod().growWeight(1.f), row_lh);
                } else if (cmd_running) {
                  el::ui::TextShimmerProps sp;
                  sp.text = ctrl->tr(L"执行中…", L"Running…");
                  sp.fontSize = secondary_fs;
                  sp.baseColor = pal.text_tertiary;
                  sp.highlightColor = subtleShimmerHighlight(pal.text_tertiary, ctrl->isDarkTheme());
                  sp.active = true;
                  el::ui::TextShimmer(sp);
                }
              });

          if (can_expand) {
            renderAnimatedDisclosure(open, [&]() {
              el::ui::Box(
                  el::Mod().fillMaxWidth().padding(22.f + delta, 0.f, 0.f, 0.f),
                  [&]() {
                    el::ui::Box(
                        el::Mod().fillMaxWidth().background(pal.bg_subtle).border(pal.border_hairline, 0.5f)
                            .radius(8.f).padding(10.f, 8.f),
                        [&]() {
                          ChatTextQuoteMeta quote_meta;
                          quote_meta.enabled = true;
                          quote_meta.site_id = L"detail:command:" + std::to_wstring(item.stable_id);
                          quote_meta.kind = QuoteSourceKind::Detail;
                          quote_meta.turn_key = std::to_wstring(item.turn);
                          quote_meta.message_id = quote_meta.site_id;
                          emitChatText(item.body, 12.5f,
                                       item.is_error ? el::Tk::kColorDanger : el::Tk::kColorTextSecondary,
                                       400, false, false, true, el::Mod().fillMaxWidth(), 18.f, std::move(quote_meta));
                        });
                  });
            });
          }
        });
        break;
      }

      case ChatDisplayItem::Kind::User:
      case ChatDisplayItem::Kind::Steering: {
        renderUserOrSteeringItem(ctrl, item, pal, body_fs, content_w);
        break;
      }

      case ChatDisplayItem::Kind::TurnProcess: {
        renderTurnProcessItem(ctrl, item, pal, body_fs);
        break;
      }

      case ChatDisplayItem::Kind::ProcessGroup: {
        renderProcessGroupItem(ctrl, item, pal, body_fs);
        break;
      }

      case ChatDisplayItem::Kind::Reasoning: {
        renderReasoningItem(ctrl, item, pal, body_fs, secondary_fs);
        break;
      }

      case ChatDisplayItem::Kind::ContextInjection: {
        renderContextInjectionItem(ctrl, item, pal, body_fs, secondary_fs);
        break;
      }

      case ChatDisplayItem::Kind::SystemPrompt: {
        renderSystemPromptItem(ctrl, item, pal, body_fs, secondary_fs);
        break;
      }

      case ChatDisplayItem::Kind::ToolCall: {
        renderToolCallItem(ctrl, item, pal, body_fs, secondary_fs);
        break;
      }

      case ChatDisplayItem::Kind::ModelRetry: {
        renderModelRetryItem(ctrl, item, pal, body_fs, secondary_fs);
        break;
      }

      case ChatDisplayItem::Kind::TurnError: {
        // 10px 槽位居中 6px 红点 + 红 600 标题 + 次级灰 400 正文 + 右对齐等宽错误码
        const float line_h = 20.f + (secondary_fs - 13.f);
        const bool show_code = !item.error_code.empty() && item.error_code != L"INTERRUPTED";

        el::FontSpec title_f = el::Tok::font(el::Tk::kFontBase);
        title_f.size = secondary_fs;
        title_f.weight = 600;
        el::FontSpec body_f = el::Tok::font(el::Tk::kFontBase);
        body_f.size = secondary_fs;
        body_f.weight = 400;
        el::FontSpec code_f = el::Tok::font(el::Tk::kFontMono);
        code_f.size = 11.f;
        code_f.weight = 400;

        const float title_w = std::ceil(el::shaper().measure(item.title, title_f, el::kInfinity, false).width);
        const float body_w =
            item.body.empty() ? 0.f : std::ceil(el::shaper().measure(item.body, body_f, el::kInfinity, false).width);
        const float code_w =
            show_code ? std::ceil(el::shaper().measure(item.error_code, code_f, el::kInfinity, false).width) : 0.f;
        const float avail_w = std::max(120.f, content_w - 10.f - 8.f - (show_code ? (code_w + 10.f) : 0.f));
        const bool inline_single_line = !item.body.empty() &&
                                        item.body.find(L'\n') == std::wstring::npos &&
                                        (title_w + 6.f + body_w + 8.f <= avail_w);

        el::ui::Row(
            el::Mod().fillMaxWidth().padding(0.f, 2.f).gapSize(8.f).alignItems(el::Align::Start),
            [&]() {
              el::ui::Box(
                  el::Mod().fixedWidth(10.f).fixedHeight(line_h)
                      .alignItems(el::Align::Center).justifyContent(el::Justify::Center),
                  [&]() { renderStatusPulseDot(6.f, pal.danger, false); });
              el::ui::Column(el::Mod().growWeight(1.f).gapSize(2.f), [&]() {
                el::ui::Row(el::Mod().fillMaxWidth().gapSize(6.f).alignItems(el::Align::Center), [&]() {
                  if (inline_single_line) {
                    emitChatText(item.title, secondary_fs, el::Tk::kColorDanger, 600, false, true, false, {}, line_h);
                    ChatTextQuoteMeta quote_meta;
                    quote_meta.enabled = true;
                    quote_meta.site_id = L"detail:error:" + std::to_wstring(item.stable_id);
                    quote_meta.kind = QuoteSourceKind::Detail;
                    quote_meta.turn_key = std::to_wstring(item.turn);
                    quote_meta.message_id = quote_meta.site_id;
                    emitChatText(item.body, secondary_fs, el::Tk::kColorTextSecondary, 400, false, false, true,
                                 el::Mod().growWeight(1.f), line_h, std::move(quote_meta));
                  } else {
                    emitChatText(item.title, secondary_fs, el::Tk::kColorDanger, 600, false, false, true,
                                 el::Mod().growWeight(1.f), line_h);
                  }
                  if (show_code) {
                    emitChatText(item.error_code, 11.f, el::Tk::kColorTextPlaceholder, 400, true, true, false,
                                 el::Mod().padding(2.f, 0.f, 0.f, 0.f), line_h);
                  }
                });
                if (!inline_single_line && !item.body.empty()) {
                  ChatTextQuoteMeta quote_meta;
                  quote_meta.enabled = true;
                  quote_meta.site_id = L"detail:error:" + std::to_wstring(item.stable_id);
                  quote_meta.kind = QuoteSourceKind::Detail;
                  quote_meta.turn_key = std::to_wstring(item.turn);
                  quote_meta.message_id = quote_meta.site_id;
                  emitChatText(item.body, secondary_fs, el::Tk::kColorTextSecondary, 400, false, false, true,
                               el::Mod().fillMaxWidth(), line_h, std::move(quote_meta));
                }
              });
            });
        break;
      }

      case ChatDisplayItem::Kind::TurnMaxTokens: {
        // 无框内联单行基线提示：7px 琥珀点 + 紧凑提示文案
        const float line_h = body_fs + 8.f;
        el::ui::Row(
            el::Mod().fillMaxWidth().padding(0.f, 4.f).gapSize(8.f).alignItems(el::Align::Start),
            [&]() {
              el::ui::Box(el::Mod().padding(0.f, (line_h - 7.f) * 0.5f, 0.f, 0.f),
                          [&]() { renderStatusPulseDot(7.f, pal.warning, false); });
              emitChatText(
                  ctrl->tr(L"已达到输出 token 上限 · 回答被截断，发送“继续”可接着输出。",
                           L"Output token limit reached · Response truncated. Send \"continue\" to keep generating."),
                  secondary_fs, el::Tk::kColorWarning, 500, false, false, true,
                  el::Mod().growWeight(1.f), line_h);
            });
        break;
      }

      case ChatDisplayItem::Kind::Assistant: {
        auto link_menu_url = el::ui::UseState(std::wstring{});
        auto link_menu_pos = el::ui::UseState(el::Point{});
        auto md_lightbox_path = el::ui::UseState(std::wstring{});
        el::ui::Column(el::Mod().fillMaxWidth().gapSize(8.f), [&]() {
          const std::wstring clean_md = stripActionCardFencesForDisplay(item.body, false);
          if (!clean_md.empty()) {
            el::ui::Key(fnv1a64("assistant:md"), [&]() {
              auto mp = buildChatMarkdownProps(
                  ctrl, clean_md, body_fs, item.turn, false,
                  [ctrl, md_lightbox_path](std::wstring_view url, std::wstring_view) mutable {
                    std::wstring local_path;
                    (void)resolveMarkdownImageCached(ctrl, url, &local_path);
                    if (!local_path.empty()) md_lightbox_path.set(local_path);
                  },
                  [link_menu_url, link_menu_pos](std::wstring_view url, el::Point pos) mutable {
                    link_menu_pos.set(pos);
                    link_menu_url.set(std::wstring(url));
                  },
                  makeChatMarkdownSelectionHandler(ctrl, ChatMarkdownSelectionSite{
                      .key = L"assistant:" + std::to_wstring(item.stable_id),
                      .kind = QuoteSourceKind::AssistantProse,
                      .turn_key = std::to_wstring(item.turn),
                      .message_id = L"assistant:" + std::to_wstring(item.stable_id),
                      .streaming = false,
                      .settled = true,
                      .raw_markdown = clean_md,
                  }));
              el::ui::Markdown(mp, el::Mod().fillMaxWidth());
            });
          }

          // 恒定挂载 ImageViewer（独立 Key + open 受控，保持内部 wasOpen/view 状态机完整）
          el::ui::Key(0x696D6776ULL, [&]() {
            const std::wstring lb_path = md_lightbox_path.get();
            std::vector<std::wstring> urls;
            if (!lb_path.empty()) urls.push_back(lb_path);
            el::ui::ImageViewerProps vp;
            vp.urls = &urls;
            vp.open = !lb_path.empty();
            vp.hideOnClickModal = true;
            vp.closeOnPressEscape = true;
            vp.showProgress = false;
            vp.showSwitch = false;
            vp.onClose = [md_lightbox_path]() mutable { md_lightbox_path.set(L""); };
            el::ui::ImageViewer(vp);
          });

          // 右键 Markdown 链接悬浮菜单（支持在侧栏打开 / 浮窗打开 / 默认应用 / 复制路径）
          if (!link_menu_url.get().empty()) {
            const std::wstring cur_url = link_menu_url.get();
            const el::Point pos = link_menu_pos.get();
            el::OverlaySpec os;
            os.z = static_cast<int32_t>(el::Tok::number(el::Tk::kZMessage));
            os.hasAnchorRect = true;
            os.anchorRect = {pos.x, pos.y, 1.f, 1.f};
            os.placement = el::Placement::BelowStart;
            os.dismissOnOutsideClick = true;
            os.onDismiss = [link_menu_url]() mutable { link_menu_url.set(L""); };
            el::EmitSpec mspec;
            mspec.kind = el::ComponentKind::Box;
            mspec.layout = el::LayoutKind::Column;
            mspec.hitTestable = true;
            el::EmitOverlay(
                os, mspec,
                el::Mod().minSize(188.f, 0.f).background(pal.bg_elevated)
                    .border(pal.border_card, 0.5f).radius(12.f).padding(4.f).gapSize(2.f),
                [&]() {
                  auto emitLinkAct = [&](std::wstring_view lbl, DshIcon ic, std::function<void()> fn) {
                    renderHoverSurface(
                        el::LayoutKind::Row,
                        el::Mod().fillMaxWidth().fixedHeight(28.f).padding(8.f, 0.f).gapSize(8.f)
                            .alignItems(el::Align::Center).cursorShape(el::CursorShape::Hand),
                        el::Color(0u), pal.bg_hover, 8.f, el::Color(0u), 0.f,
                        [link_menu_url, f = std::move(fn)](el::Event& ev) mutable {
                          if (ev.type == el::EventType::PointerDown && ev.button == 0) {
                            link_menu_url.set(L"");
                            if (f) f();
                            ev.stop();
                            return true;
                          }
                          return false;
                        },
                        [&]() {
                          renderDshIcon(ic, 13.f, pal.text_secondary);
                          emitChatText(lbl, 12.5f, el::Tk::kColorTextPrimary);
                        });
                  };
                  emitLinkAct(ctrl->tr(L"在侧栏打开", L"Open in sidebar"), DshIcon::PanelRight,
                              [ctrl, cur_url]() { ctrl->openChatLink(cur_url); });
                  emitLinkAct(ctrl->tr(L"在浮窗打开", L"Open in floating pane"), DshIcon::Maximize,
                              [ctrl, cur_url]() { ctrl->openChatLinkInFloat(cur_url); });
                  emitLinkAct(ctrl->tr(L"在默认应用中打开", L"Open in default app"), DshIcon::ExternalLink,
                              [ctrl, cur_url]() { ctrl->openExternalPath(cur_url); });
                  emitLinkAct(ctrl->tr(L"复制链接 / 路径", L"Copy link / path"), DshIcon::Copy,
                              [ctrl, cur_url]() {
                                ctrl->copyTextWithToast(cur_url, std::wstring(ctrl->tr(L"已复制链接", L"Copied link")));
                              });
                });
          }

          if (item.interrupted) {
            el::ui::Key(fnv1a64("assistant:stopped_tag"), [&]() {
              // 中断状态标签：无框 8px 淡底 11px 小标签
              el::ui::Row(
                  el::Mod().background(pal.bg_hover).radius(8.f).padding(8.f, 2.f).alignItems(el::Align::Center),
                  [&]() { emitChatText(ctrl->tr(L"已停止", L"Stopped"), 11.f, el::Tk::kColorTextPlaceholder, 400); });
            });
          }
        });
        break;
      }

      case ChatDisplayItem::Kind::TurnTail: {
        const std::string tail_msg_id =
            !item.assistant_msg_id.empty() ? item.assistant_msg_id : ("turn-" + std::to_string(item.stable_id));
        ScopedAssistantActionContext ra_ctx(tail_msg_id, body_fs);
        renderTurnTailItem(ctrl, item, pal, body_fs, content_w);
        break;
      }
    }
    };
    if (is_focused) {
      el::ui::Box(
          el::Mod()
              .fillMaxWidth()
              .background(pal.accent.withAlpha(0.06f))
              .border(pal.accent.withAlpha(0.42f), 1.f)
              .radius(10.f)
              .padding(8.f, 4.f),
          emitInner);
    } else {
      emitInner();
    }
  });
}

}  // namespace dsh::ui
