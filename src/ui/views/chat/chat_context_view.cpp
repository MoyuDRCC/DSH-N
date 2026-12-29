#include "ui/views/chat/chat_context_view.h"

#include "base/utf.h"
#include "ui/theme/dsh_icons.h"
#include "ui/theme/motion_primitives.h"
#include "ui/widgets/view_common.h"

#include <algorithm>
#include <string>

namespace dsh::ui {

namespace {

void renderContextMonoText(std::wstring_view text, el::TokenId color_tok = el::Tk::kColorTextSecondary) {
  el::FontSpec bf = el::Tok::font(el::Tk::kFontMono);
  bf.size = 11.f;
  bf.weight = 400;
  bf.lineHeight = 16.f;
  el::ui::TextProps bp{text, el::Tk::kFontMono, color_tok};
  bp.fontSpec = &bf;
  bp.selectable = true;
  el::ui::Text(bp, el::Mod().fillMaxWidth());
}

void renderContextCaption(std::wstring_view text) {
  el::FontSpec cf = el::Tok::font(el::Tk::kFontBase);
  cf.size = 11.f;
  cf.weight = 400;
  cf.lineHeight = 16.f;
  el::ui::TextProps cp{text, el::Tk::kFontBase, captionLabelToken()};
  cp.fontSpec = &cf;
  el::ui::Text(cp, el::Mod().fillMaxWidth());
}

void renderContextKvRow(std::wstring_view key, std::wstring_view val) {
  el::ui::Row(el::Mod().fillMaxWidth().gapSize(8.f).alignItems(el::Align::Start), [&]() {
    el::FontSpec kf = el::Tok::font(el::Tk::kFontMono);
    kf.size = 11.f;
    kf.weight = 500;
    kf.lineHeight = 16.f;
    el::ui::TextProps kp{key, el::Tk::kFontMono, captionLabelToken()};
    kp.fontSpec = &kf;
    el::ui::Text(kp, el::Mod().minSize(88.f, 0.f));

    renderContextMonoText(val, el::Tk::kColorTextSecondary);
  });
}

void renderSourceFieldsTable(const nlohmann::json& src, bool form_rendered, const DshPalette& pal) {
  if (!src.is_object()) return;
  std::vector<std::pair<std::wstring, std::wstring>> rows;
  for (const auto& [k, v] : src.items()) {
    if (k == "kind" || k == "_contentTexts") continue;
    if (form_rendered && k == "form") continue;
    std::string vs = v.is_string() ? v.get<std::string>() : v.dump();
    if (vs.size() > 2000) vs = utf::capUtf8Prefix(vs, 2000) + "…";
    rows.emplace_back(utf::utf8ToWide(k), utf::utf8ToWide(vs));
  }
  if (rows.empty()) return;
  el::ui::Box(el::Mod().fillMaxWidth().fixedHeight(0.5f).background(pal.border_hairline).margin(el::Edges(0.f, 6.f)));
  el::ui::Column(el::Mod().fillMaxWidth().gapSize(4.f), [&]() {
    for (const auto& [k, v] : rows) {
      renderContextKvRow(k, v);
    }
  });
}

std::wstring instructionActionLabel(std::string_view action, bool baseline, bool en) {
  if (action == "remove") return en ? L"removed" : L"已移除";
  if (baseline) return en ? L"loaded" : L"已载入";
  if (action == "set") return en ? L"added" : L"已新增";
  return en ? L"updated" : L"已更新";
}

// 对 7 种 form 分派结构化内容渲染
void renderStructuredContextBody(const std::shared_ptr<AppController>& ctrl,
                                 const ChatDisplayItem& item,
                                 const DshPalette& pal) {
  const bool en = ctrl->isEnglish();
  // 1) developer/message 工具动态增删块
  if (item.context_role == "tool-update") {
    el::ui::Column(el::Mod().fillMaxWidth().gapSize(4.f), [&]() {
      if (!item.tool_additions.empty()) {
        std::wstring joined;
        for (size_t i = 0; i < item.tool_additions.size(); ++i) {
          if (i > 0) joined += L", ";
          joined += item.tool_additions[i];
        }
        renderContextMonoText((en ? L"Added: " : L"新增：") + joined);
      }
      if (!item.tool_removals.empty()) {
        std::wstring joined;
        for (size_t i = 0; i < item.tool_removals.size(); ++i) {
          if (i > 0) joined += L", ";
          joined += item.tool_removals[i];
        }
        renderContextMonoText((en ? L"Removed: " : L"移除：") + joined);
      }
    });
    return;
  }

  const nlohmann::json parsed_src = item.hasContextSource() ? item.parseContextSource() : nlohmann::json();
  const nlohmann::json* src = (parsed_src.is_object() && !parsed_src.empty()) ? &parsed_src : nullptr;
  const std::string& form = item.context_form;

  // 2) instructions form（AGENTS.md 等指令文件变更清单 + 模型正文）
  if (form == "instructions" && src && src->contains("changes") && (*src)["changes"].is_array() &&
      !(*src)["changes"].empty()) {
    const bool baseline = src->value("baseline", false);
    el::ui::Column(el::Mod().fillMaxWidth().gapSize(4.f), [&]() {
      for (const auto& ch : (*src)["changes"]) {
        if (!ch.is_object()) continue;
        const std::string path = ch.value("path", std::string{});
        const std::string act = ch.value("action", std::string{"set"});
        if (path.empty()) continue;
        renderContextKvRow(instructionActionLabel(act, baseline, en), utf::utf8ToWide(path));
      }
      if (!item.body.empty()) {
        el::ui::Box(el::Mod().fillMaxWidth().fixedHeight(0.5f).background(pal.border_hairline).margin(el::Edges(0.f, 4.f)));
        renderContextMonoText(item.body);
      }
    });
    return;
  }

  // 3) catalog form（技能目录清单，最多 200 条）
  if (form == "catalog" && src && src->contains("entries") && (*src)["entries"].is_array()) {
    const auto& entries = (*src)["entries"];
    el::ui::Column(el::Mod().fillMaxWidth().gapSize(4.f), [&]() {
      if (src->value("replaces", false)) {
        renderContextCaption(en ? L"Replaces earlier catalog" : L"替换先前的目录");
      }
      const size_t limit = std::min<size_t>(entries.size(), 200u);
      for (size_t i = 0; i < limit; ++i) {
        if (!entries[i].is_object()) continue;
        const std::wstring name = utf::utf8ToWide(entries[i].value("name", std::string{}));
        const std::wstring desc = utf::utf8ToWide(entries[i].value("description", std::string{}));
        if (!name.empty()) renderContextKvRow(name, desc);
      }
      if (entries.size() > limit) {
        renderContextCaption(
            en ? (L"… " + std::to_wstring(entries.size() - limit) + L" more")
               : (L"…还有 " + std::to_wstring(entries.size() - limit) + L" 条"));
      }
    });
    return;
  }

  // 4) snapshot form（runtime-context / time-context 结构化分段）
  if (form == "snapshot" && src && src->contains("sections") && (*src)["sections"].is_array() &&
      !(*src)["sections"].empty()) {
    el::ui::Column(el::Mod().fillMaxWidth().gapSize(6.f), [&]() {
      if (src->value("supersedes", false)) {
        renderContextCaption(en ? L"Supersedes earlier snapshot" : L"取代先前的快照");
      }
      for (const auto& sec : (*src)["sections"]) {
        if (!sec.is_object()) continue;
        const std::wstring sname = utf::utf8ToWide(sec.value("name", std::string{}));
        const std::wstring stext = utf::utf8ToWide(sec.value("text", std::string{}));
        if (!sname.empty() || !stext.empty()) {
          renderContextKvRow(sname, stext);
        }
      }
    });
    return;
  }

  // 5) relay form（跨会话中继）
  if (form == "relay" && src && src->contains("session") && (*src)["session"].is_string()) {
    el::ui::Column(el::Mod().fillMaxWidth().gapSize(4.f), [&]() {
      renderContextCaption(
          (en ? L"From session " : L"来自会话 ") + utf::utf8ToWide((*src)["session"].get<std::string>()));
      if (!item.body.empty()) renderContextMonoText(item.body);
    });
    return;
  }

  // 6) recall form（跨会话召回明细）
  if (form == "recall" && src && src->contains("sessions") && (*src)["sessions"].is_array()) {
    el::ui::Column(el::Mod().fillMaxWidth().gapSize(4.f), [&]() {
      for (const auto& rs : (*src)["sessions"]) {
        if (!rs.is_object()) continue;
        const std::wstring lb = utf::utf8ToWide(rs.value("label", rs.value("sessionId", std::string{})));
        const int kept = rs.value("kept", 0);
        const int omitted = rs.value("omitted", 0);
        const bool trunc = rs.value("truncated", false);
        std::wstring meta = en ? (L"kept " + std::to_wstring(kept) + L" · omitted " + std::to_wstring(omitted))
                               : (L"保留 " + std::to_wstring(kept) + L" 条 · 省略 " + std::to_wstring(omitted) + L" 条");
        if (trunc) meta += en ? L" · truncated" : L" · 已截断";
        renderContextKvRow(lb, meta);
      }
      if (!item.body.empty()) {
        el::ui::Box(el::Mod().fillMaxWidth().fixedHeight(0.5f).background(pal.border_hairline).margin(el::Edges(0.f, 4.f)));
        renderContextMonoText(item.body);
      }
    });
    return;
  }

  // 7) notice / OpaqueBody 兜底：模型正文 + 其余 source 字段表
  el::ui::Column(el::Mod().fillMaxWidth().gapSize(4.f), [&]() {
    if (!item.body.empty()) renderContextMonoText(item.body);
    if (src) renderSourceFieldsTable(*src, form == "notice", pal);
  });
}

}  // namespace

el::ui::MarkdownProps buildChatMarkdownProps(
    const std::shared_ptr<AppController>& ctrl,
    std::wstring_view markdown,
    float body_fs,
    int active_turn,
    bool streaming,
    std::function<void(std::wstring_view, std::wstring_view)> on_image_click,
    std::function<void(std::wstring_view, el::Point)> on_link_context_menu,
    std::function<void(const el::ui::MarkdownSelection&)> on_selection_change) {
  el::ui::MarkdownProps mp;
  mp.markdown = markdown;
  mp.fontSize = body_fs;
  mp.codeFontSize = static_cast<float>(ctrl->codeFontSizePx());
  mp.blockGap = 16.f;
  mp.lineHeightScale = (body_fs + 10.f) / std::max(10.f, body_fs);
  mp.proseCleanStyle = true;
  mp.enableCodeLineNumber = false;
  mp.enableCodeCollapse = false;
  mp.streaming = streaming;
  mp.enableAnimate = streaming;
  mp.showStreamingCaret = streaming;
  mp.streamingAutoClose = streaming;
  mp.animateBlockEnter = streaming;
  mp.selectable = true;
  mp.enableGfm = true;
  mp.enableLatex = true;
  mp.enableMermaid = true;
  mp.stickyCodeBlockHeader = true;
  mp.scrollContainer = el::ui::UseContext<ChatStreamRefContext>().ref;
  mp.locale = ctrl->isEnglish() ? &el::ui::markdownLocaleEnUS() : &el::ui::markdownLocaleZhCN();
  mp.onLinkClick = [ctrl](std::wstring_view url) { ctrl->openChatLink(url); };
  if (on_link_context_menu) {
    mp.onLinkContextMenu = std::move(on_link_context_menu);
  }
  mp.imageLoader = [ctrl](std::wstring_view src) -> el::ImageHandle {
    return resolveMarkdownImageCached(ctrl, src, nullptr);
  };
  mp.imageVersion = markdownImageCacheVersion(ctrl);
  if (on_image_click) {
    mp.onImageClick = std::move(on_image_click);
  }
  if (on_selection_change) {
    mp.onSelectionChange = std::move(on_selection_change);
  }
  mp.inlineCodeLinkResolver = [ctrl, active_turn](std::wstring_view code) {
    return ctrl->resolveChatInlineCodeLink(active_turn, code);
  };
  mp.inlineCodeResolverKey = ctrl->chatInlineCodeResolverKey();
  return mp;
}

void renderContextInjectionItem(const std::shared_ptr<AppController>& ctrl,
                                const ChatDisplayItem& item,
                                const DshPalette& pal,
                                float body_fs,
                                float secondary_fs) {
  const float delta = body_fs - 14.f;
  auto row_hover = el::ui::UseState(false);
  const bool hot = row_hover.get();
  const el::Color fg = hot ? pal.text_secondary : pal.text_tertiary;
  const el::TokenId txt_tok = hot ? el::Tk::kColorTextSecondary : el::Tk::kColorTextPlaceholder;

  const bool is_single_tool =
      item.context_role == "tool-update" && (item.tool_additions.size() + item.tool_removals.size() == 1);
  const bool expandable = !is_single_tool;

  const std::wstring& notice_summary = item.context_notice_summary;

  el::ui::Column(el::Mod().fillMaxWidth(), [&]() {
    el::ui::Row(
        el::Mod()
            .fillMaxWidth()
            .fixedHeight(24.f + delta)
            .gapSize(6.f)
            .alignItems(el::Align::Center)
            .cursorShape(expandable ? el::CursorShape::Hand : el::CursorShape::Arrow),
        makeHoverClickHandler(row_hover, expandable, [ctrl, id = item.stable_id]() { ctrl->toggleItemCollapsed(id); }),
        [&]() {
          const float ic_sz = 14.f + delta;
          auto drawIcon = [role = item.context_role, ic_sz, fg]() {
            if (role == "tool-update") {
              renderDshIcon(DshIcon::BrowseDoc, ic_sz, fg);
            } else if (role == "recall") {
              renderDshIcon(DshIcon::QueueChat, ic_sz, fg);
            } else {
              renderDshIcon(DshIcon::ContextInjection, ic_sz, fg);
            }
          };
          if (expandable) {
            renderCrossFadeSlotChevron(hot || !item.collapsed, !item.collapsed, ic_sz, drawIcon, fg, false);
          } else {
            el::ui::Box(
                el::Mod()
                    .fixedWidth(ic_sz + 2.f)
                    .fixedHeight(ic_sz + 2.f)
                    .alignItems(el::Align::Center)
                    .justifyContent(el::Justify::Center),
                drawIcon);
          }

          el::FontSpec hf = el::Tok::font(el::Tk::kFontBase);
          hf.size = secondary_fs;
          hf.weight = 400;
          hf.lineHeight = 24.f + delta;
          el::ui::TextProps tp{item.title, el::Tk::kFontBase, txt_tok};
          tp.fontSpec = &hf;
          el::ui::Text(tp);

          if (!item.tool_summary.empty()) {
            el::ui::Box(el::Mod().padding(2.f, 0.f), [&]() {
              el::ui::Box(el::Mod().fixedWidth(2.f).fixedHeight(2.f).background(pal.text_muted).radius(1.f));
            });
            el::FontSpec pf = el::Tok::font(el::Tk::kFontBase);
            pf.size = secondary_fs;
            pf.lineHeight = 24.f + delta;
            el::ui::TextProps pp{item.tool_summary, el::Tk::kFontBase, txt_tok};
            pp.fontSpec = &pf;
            pp.maxLines = 1;
            pp.ellipsis = true;
            if (notice_summary.empty()) {
              el::ui::Text(pp, el::Mod().growWeight(1.f));
            } else {
              el::ui::Text(pp);
              el::ui::Box(el::Mod().padding(2.f, 0.f), [&]() {
                el::ui::Box(el::Mod().fixedWidth(2.f).fixedHeight(2.f).background(pal.text_muted).radius(1.f));
              });
              el::ui::TextProps np{notice_summary, el::Tk::kFontBase, txt_tok};
              np.fontSpec = &pf;
              np.maxLines = 1;
              np.ellipsis = true;
              el::ui::Text(np, el::Mod().growWeight(1.f));
            }
          }
        });

    if (expandable) {
      el::ui::Key(0x6C01u, [&]() {
        renderAnimatedDisclosure(!item.collapsed, [&]() {
          el::ui::Box(el::Mod().fillMaxWidth().padding(22.f + delta, 4.f, 0.f, 4.f), [&]() {
            el::ui::Box(
                el::Mod().fillMaxWidth().background(pal.bg_subtle).radius(8.f).padding(12.f, 10.f, 16.f, 12.f),
                [&]() {
                  (void)renderBoundedScrollContainer(
                      141.f, false, pal.bg_subtle, 0.f, 0.f, 0.f,
                      [&]() { renderStructuredContextBody(ctrl, item, pal); });
                });
          });
        });
      });
    }
  });
}

void renderSystemPromptItem(const std::shared_ptr<AppController>& ctrl,
                            const ChatDisplayItem& item,
                            const DshPalette& pal,
                            float body_fs,
                            float secondary_fs) {
  const float delta = body_fs - 14.f;
  const bool en = ctrl->isEnglish();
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
          const float ic_sz = 14.f + delta;
          renderCrossFadeSlotChevron(
              hot || !item.collapsed, !item.collapsed, ic_sz,
              [ic_sz, fg]() { renderDshIcon(DshIcon::BrowseDoc, ic_sz, fg); },
              fg, false);

          el::FontSpec hf = el::Tok::font(el::Tk::kFontBase);
          hf.size = secondary_fs;
          hf.weight = 400;
          hf.lineHeight = 24.f + delta;
          el::ui::TextProps tp{item.title, el::Tk::kFontBase, txt_tok};
          tp.fontSpec = &hf;
          el::ui::Text(tp);

          if (!item.tool_summary.empty()) {
            el::ui::Box(el::Mod().padding(2.f, 0.f), [&]() {
              el::ui::Box(el::Mod().fixedWidth(2.f).fixedHeight(2.f).background(pal.text_muted).radius(1.f));
            });
            el::FontSpec pf = el::Tok::font(el::Tk::kFontBase);
            pf.size = secondary_fs;
            pf.lineHeight = 24.f + delta;
            el::ui::TextProps pp{item.tool_summary, el::Tk::kFontBase, txt_tok};
            pp.fontSpec = &pf;
            pp.maxLines = 1;
            pp.ellipsis = true;
            el::ui::Text(pp, el::Mod().growWeight(1.f));
          }
        });

    renderAnimatedDisclosure(!item.collapsed, [&]() {
      el::ui::Box(el::Mod().fillMaxWidth().padding(22.f + delta, 4.f, 0.f, 4.f), [&]() {
        el::ui::Box(
            el::Mod().fillMaxWidth().background(pal.bg_subtle).radius(8.f).padding(12.f, 10.f, 16.f, 12.f),
            [&]() {
              (void)renderBoundedScrollContainer(
                  141.f, false, pal.bg_subtle, 0.f, 0.f, 0.f,
                  [&]() {
                    const nlohmann::json parsed_src =
                        item.hasContextSource() ? item.parseContextSource() : nlohmann::json();
                    const nlohmann::json* src =
                        (parsed_src.is_object() && !parsed_src.empty()) ? &parsed_src : nullptr;
                    if (src && src->contains("sections") && (*src)["sections"].is_array()) {
                      const nlohmann::json* texts =
                          (src->contains("_contentTexts") && (*src)["_contentTexts"].is_array())
                              ? &(*src)["_contentTexts"]
                              : nullptr;
                      el::ui::Column(el::Mod().fillMaxWidth().gapSize(6.f), [&]() {
                        if (src->value("reset", false)) {
                          renderContextCaption(
                              en ? L"Replaces all earlier system-prompt sections"
                                 : L"替换此前全部系统提示词章节");
                        }
                        for (const auto& sec : (*src)["sections"]) {
                          if (!sec.is_object()) continue;
                          const std::wstring sname = utf::utf8ToWide(sec.value("name", std::string{}));
                          const std::string st = sec.value("state", std::string{"active"});
                          const std::wstring badge =
                              (st == "retired") ? (en ? L"removed" : L"移除") : (en ? L"updated" : L"更新");
                          std::wstring body_part;
                          if (texts) {
                            const int cidx = sec.value("contentIndex", -1);
                            if (cidx >= 0 && static_cast<size_t>(cidx) < texts->size() && (*texts)[cidx].is_string()) {
                              body_part = utf::utf8ToWide(
                                  utf::capUtf8Prefix((*texts)[cidx].get_ref<const std::string&>(), 2000));
                            } else if (sec.contains("noticeIndex") && sec["noticeIndex"].is_array() &&
                                       !sec["noticeIndex"].empty() && sec["noticeIndex"][0].is_number_integer()) {
                              const int nidx = sec["noticeIndex"][0].get<int>();
                              if (nidx >= 0 && static_cast<size_t>(nidx) < texts->size() && (*texts)[nidx].is_string()) {
                                body_part = utf::utf8ToWide((*texts)[nidx].get<std::string>());
                              }
                            }
                          }
                          renderContextKvRow(sname + L" (" + badge + L")", body_part);
                        }
                      });
                    } else if (!item.body.empty()) {
                      renderContextMonoText(item.body);
                    }
                  });
            });
      });
    });
  });
}

}  // namespace dsh::ui
