#include "ui/views/shell/dock_chat_view.h"

#include "base/utf.h"
#include "ui/model/secret_text_masker.h"
#include "ui/model/session_projector.h"
#include "ui/theme/dsh_icons.h"
#include "ui/theme/motion_primitives.h"
#include "ui/views/chat/action_card_view.h"
#include "ui/widgets/view_common.h"

#include <memory>
#include <string>
#include <vector>

namespace dsh::ui {

namespace {

struct DockEmbeddedSessionCache {
  std::string session_id;
  uint64_t loaded_tick = 0;
  uint64_t request_seq = 0;
  std::wstring title;
  std::vector<ChatDisplayItem> items;
  bool loaded = false;
  bool loading = false;
  std::wstring error;
};

}  // namespace

void renderDockSessionChatTab(const std::shared_ptr<AppController>& ctrl,
                              const DshPalette& pal,
                              const el::dock::DockTab& tab) {
  const std::string target_sid = utf::wideToUtf8(tab.contentId);
  auto cache_st = el::ui::UseState(std::make_shared<DockEmbeddedSessionCache>());
  auto reply_draft = el::ui::UseState(std::wstring{});
  auto last_running = el::ui::UseState(false);
  auto cache = cache_st.peek();

  bool is_side_chat = false;
  bool is_running_bg = false;
  for (const auto& r : ctrl->sessions()) {
    if (r.id == target_sid) {
      is_side_chat = (r.origin == "side");
      is_running_bg = r.running_bg;
      break;
    }
  }
  const bool just_finished = last_running.peek() && !is_running_bg;
  if (last_running.peek() != is_running_bg) {
    last_running.mutate() = is_running_bg;
  }

  const uint64_t cur_gen = ctrl->chatViewGeneration();
  const bool need_reload =
      (cache->session_id != target_sid) || (!cache->loaded && !cache->loading) || just_finished ||
      (target_sid == ctrl->activeSessionId() && cache->loaded_tick != cur_gen);
  if (need_reload) {
    cache->session_id = target_sid;
    cache->loaded_tick = cur_gen;
    cache->error.clear();

    if (target_sid == ctrl->activeSessionId()) {
      cache->loading = false;
      cache->loaded = true;
      cache->title = ctrl->activeSessionTitle();
      cache->items = ctrl->activeItems();
    } else {
      cache->loading = true;
      cache->loaded = false;
      const uint64_t req_seq = ++cache->request_seq;
      const bool eng = ctrl->isEnglish();
      const std::wstring fallback_title = tab.title;
      ctrl->loadSessionEventsSnapshotAsync(
          target_sid,
          [cache, target_sid, req_seq, eng, fallback_title](
              Result<std::vector<compat::SessionEvent>> loaded_ev) {
            if (cache->session_id != target_sid || cache->request_seq != req_seq) return;
            cache->loading = false;
            cache->loaded = true;
            if (!loaded_ev) {
              cache->items.clear();
              cache->error = utf::utf8ToWide(loaded_ev.error().message);
            } else {
              SessionViewProjector::Options popts;
              popts.english = eng;
              popts.session_id = target_sid;
              const auto res = SessionViewProjector::projectEvents(loaded_ev.value(), std::move(popts));
              cache->items = res.items;
              cache->title = !res.title.empty() ? res.title : fallback_title;
              cache->error.clear();
            }
          });
    }
  }

  el::ui::Column(el::Mod().fillMaxSize().background(pal.bg_canvas), [&]() {
    // 顶部 38px 嵌入式会话工具栏：标题 + 刷新 + 切为主会话
    el::ui::Row(
        el::Mod()
            .fillMaxWidth()
            .fixedHeight(38.f)
            .padding(14.f, 0.f, 8.f, 0.f)
            .gapSize(6.f)
            .alignItems(el::Align::Center),
        [&]() {
          if (is_running_bg) {
            renderStateDot(SessionDotState::Ongoing, pal.accent, 14.f);
          } else {
            renderDshIcon(is_side_chat ? DshIcon::SplitColumns : DshIcon::BotPreset, 14.f, pal.accent);
          }
          el::FontSpec tf = el::Tok::font(el::Tk::kFontBase);
          tf.size = 12.5f;
          tf.weight = 600;
          el::ui::TextProps tp{cache->title.empty() ? tab.title : cache->title,
                               el::Tk::kFontBase, el::Tk::kColorTextPrimary};
          tp.fontSpec = &tf;
          tp.maxLines = 1;
          tp.ellipsis = true;
          el::ui::Text(tp, el::Mod().growWeight(1.f));

          renderSmallIconBtn(
              26.f, [&]() { renderDshIcon(DshIcon::Refresh, 13.5f, pal.text_secondary); },
              [cache]() {
                cache->loaded = false;
                cache->loading = false;
                el::requestCompose();
              });

          renderHoverSurface(
              el::LayoutKind::Row,
              el::Mod().fixedHeight(24.f).padding(8.f, 0.f).gapSize(4.f)
                  .alignItems(el::Align::Center).cursorShape(el::CursorShape::Hand),
              pal.bg_surface, pal.bg_hover, 6.f, pal.border_hairline, 0.5f,
              [ctrl, target_sid](el::Event& ev) {
                if (ev.type == el::EventType::PointerDown && ev.button == 0) {
                  ctrl->selectSession(target_sid);
                  ev.stop();
                  return true;
                }
                return false;
              },
              [&]() {
                el::FontSpec jf = el::Tok::font(el::Tk::kFontBase);
                jf.size = 11.5f;
                jf.weight = 500;
                el::ui::TextProps jp{ctrl->tr(L"在主区打开", L"Open in main"),
                                     el::Tk::kFontBase, el::Tk::kColorTextSecondary};
                jp.fontSpec = &jf;
                el::ui::Text(jp);
              });
        });

    el::ui::Box(el::Mod().fillMaxWidth().fixedHeight(0.5f).background(pal.border_hairline));

    // 对话流主体
    el::ui::Scroll(el::ui::ScrollProps{}, el::Mod().fillMaxWidth().growWeight(1.f).clipContent(), [&]() {
      el::ui::Column(el::Mod().fillMaxWidth().padding(14.f, 12.f).gapSize(10.f), [&]() {
        if (!cache->error.empty()) {
          el::ui::Text(el::ui::TextProps{cache->error, el::Tk::kFontBase, el::Tk::kColorDanger},
                       el::Mod().fillMaxWidth());
          return;
        }
        if (cache->loading && cache->items.empty()) {
          el::ui::Text(el::ui::TextProps{
                           ctrl->tr(L"正在加载会话记录…", L"Loading session messages…"),
                           el::Tk::kFontBase, el::Tk::kColorTextPlaceholder},
                       el::Mod().fillMaxWidth());
          return;
        }
        if (cache->items.empty()) {
          el::ui::Text(el::ui::TextProps{
                           ctrl->tr(L"该会话暂无消息记录", L"No messages in this session yet"),
                           el::Tk::kFontBase, el::Tk::kColorTextPlaceholder},
                       el::Mod().fillMaxWidth());
          return;
        }

        const float body_fs = std::max(12.5f, ctrl->resolvedBodyFontSize() - 1.f);
        for (const auto& it : cache->items) {
          el::ui::Key(it.stable_id, [&]() {
            if (it.kind == ChatDisplayItem::Kind::User || it.kind == ChatDisplayItem::Kind::Steering) {
              const std::wstring masked_body = maskUserSecretsForDisplay(it.body);
              el::ui::Box(
                  el::Mod()
                      .fillMaxWidth()
                      .background(pal.bg_user_bubble)
                      .radius(14.f)
                      .padding(12.f, 9.f),
                  [&]() {
                    el::FontSpec uf = el::Tok::font(el::Tk::kFontBase);
                    uf.size = body_fs;
                    el::ui::TextProps up{masked_body, el::Tk::kFontBase, el::Tk::kColorTextPrimary};
                    up.fontSpec = &uf;
                    el::ui::Text(up, el::Mod().fillMaxWidth());
                  });
            } else if (it.kind == ChatDisplayItem::Kind::Assistant && !it.body.empty()) {
              const std::wstring clean_md = stripActionCardFencesForDisplay(it.body, false);
              el::ui::Column(el::Mod().fillMaxWidth().gapSize(6.f), [&]() {
                el::ui::MarkdownProps mp;
                mp.markdown = clean_md;
                mp.fontSize = body_fs;
                mp.onLinkClick = [ctrl](std::wstring_view u) { ctrl->openChatLink(u); };
                el::ui::Markdown(mp, el::Mod().fillMaxWidth());
                if (is_side_chat && ctrl->isSidechatEnabled()) {
                  el::ui::Row(el::Mod().fillMaxWidth().gapSize(6.f).alignItems(el::Align::Center), [&]() {
                    renderHoverSurface(
                        el::LayoutKind::Row,
                        el::Mod().fixedHeight(24.f).padding(8.f, 0.f).gapSize(5.f)
                            .alignItems(el::Align::Center).cursorShape(el::CursorShape::Hand),
                        pal.bg_subtle, pal.bg_hover, 6.f, pal.border_hairline, 0.5f,
                        [ctrl, clean_md](el::Event& ev) {
                          if (ev.type != el::EventType::PointerDown || ev.button != 0) return false;
                          ctrl->insertSidechatQuoteToMain(clean_md);
                          ev.stop();
                          return true;
                        },
                        [&]() {
                          renderDshIcon(DshIcon::QueueChat, 12.f, pal.accent);
                          el::FontSpec qf = el::Tok::font(el::Tk::kFontBase);
                          qf.size = 11.5f;
                          qf.weight = 500;
                          el::ui::TextProps qp{ctrl->tr(L"引用到主对话", L"Add to main conversation"),
                                               el::Tk::kFontBase, el::Tk::kColorTextSecondary};
                          qp.fontSpec = &qf;
                          el::ui::Text(qp);
                        });
                  });
                }
              });
            } else if (it.kind == ChatDisplayItem::Kind::ToolCall) {
              el::ui::Row(
                  el::Mod()
                      .fillMaxWidth()
                      .background(pal.bg_subtle)
                      .border(pal.border_hairline, 0.5f)
                      .radius(8.f)
                      .padding(8.f, 5.f)
                      .gapSize(6.f)
                      .alignItems(el::Align::Center),
                  [&]() {
                    renderDshIcon(DshIcon::WrenchTool, 12.f, pal.text_tertiary);
                    el::FontSpec tf = el::Tok::font(el::Tk::kFontMono);
                    tf.size = 11.5f;
                    const std::wstring lbl = it.title + (it.tool_summary.empty() ? L"" : (L" · " + it.tool_summary));
                    el::ui::TextProps tp{lbl, el::Tk::kFontMono, el::Tk::kColorTextSecondary};
                    tp.fontSpec = &tf;
                    tp.maxLines = 1;
                    tp.ellipsis = true;
                    el::ui::Text(tp, el::Mod().growWeight(1.f));
                  });
            }
          });
        }
      });
    });

    // 底部快速追问输入框（可直接向该会话投递跟进指令）
    el::ui::Box(el::Mod().fillMaxWidth().fixedHeight(0.5f).background(pal.border_hairline));
    el::ui::Row(
        el::Mod().fillMaxWidth().padding(10.f, 8.f).gapSize(8.f).alignItems(el::Align::Center),
        [&]() {
          el::ui::InputProps in;
          in.value = reply_draft.get();
          in.size = el::ControlSize::Sm;
          in.placeholder = ctrl->tr(L"向此会话发送跟进消息…", L"Send follow-up to this session…");
          in.onChange = [reply_draft](std::wstring v) mutable { reply_draft.set(std::move(v)); };
          in.onKeyDown = [ctrl, target_sid, reply_draft, cache](el::Event& ev) mutable -> bool {
            if (ev.vk == el::Key::kEnter && !reply_draft.peek().empty()) {
              const std::wstring msg = reply_draft.peek();
              reply_draft.set(L"");
              ctrl->sendFollowUpToSession(target_sid, utf::wideToUtf8(msg), [cache](bool ok) {
                if (ok) {
                  cache->loaded = false;
                  cache->loading = false;
                }
              });
              return true;
            }
            return false;
          };
          el::ui::Input(in, el::Mod().growWeight(1.f));

          el::ui::ButtonProps send_b;
          send_b.label = ctrl->tr(L"发送", L"Send");
          send_b.type = el::ui::ButtonType::Primary;
          send_b.size = el::ControlSize::Sm;
          send_b.disabled = reply_draft.get().empty();
          send_b.onClick = [ctrl, target_sid, reply_draft, cache]() mutable {
            if (reply_draft.peek().empty()) return;
            const std::wstring msg = reply_draft.peek();
            reply_draft.set(L"");
            ctrl->sendFollowUpToSession(target_sid, utf::wideToUtf8(msg), [cache](bool ok) {
              if (ok) {
                cache->loaded = false;
                cache->loading = false;
              }
            });
          };
          el::ui::Button(send_b);
        });
  });
}

}  // namespace dsh::ui
