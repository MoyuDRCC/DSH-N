#include "ui/views/shell/dock_chat_view.h"

#include "base/utf.h"
#include "ui/model/secret_text_masker.h"
#include "ui/model/session_projector.h"
#include "ui/plugin_ui/ui_plugin_host.h"
#include "ui/theme/dsh_icons.h"
#include "ui/theme/motion_primitives.h"
#include "ui/views/chat/action_card_view.h"
#include "ui/views/chat/composer_prompts_view.h"
#include "ui/views/chat/composer_view.h"
#include "ui/views/chat/hero_controls_view.h"
#include "ui/widgets/dsh_tooltip.h"
#include "ui/widgets/view_common.h"

#include <cmath>
#include <cwctype>
#include <functional>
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
  // 按 target_sid 隔离不同 Dock 会话 Tab 的全部局部 Hook 状态与缓存，杜绝跨 Tab 串台
  el::ui::Key(std::hash<std::string>{}(target_sid) ^ 0xD0C0u, [&]() {
  auto cache_st = el::ui::UseState(std::make_shared<DockEmbeddedSessionCache>());
  auto last_running = el::ui::UseState(false);
  // Dock 会话输入框局部状态（按 target_sid 隔离，与主区互不干扰）
  auto dock_focus_seq = el::ui::UseState<uint64_t>(0u);
  auto dock_caret = el::ui::UseState<int>(-1);
  auto dock_add_open = el::ui::UseState<bool>(false);
  auto dock_add_active = el::ui::UseState<int>(0);
  auto dock_add_scroll = el::ui::UseState<float>(0.f);
  auto dock_lightbox = el::ui::UseState(std::wstring{});
  auto dock_scroll_dismiss = el::ui::UseState<uint64_t>(0u);
  auto dock_last_scroll_off = el::ui::UseState<float>(0.f);
  auto dock_open_tips = el::ui::UseMemo<std::shared_ptr<int>>(
      0xD0C6u, []() { return std::make_shared<int>(0); });
  auto& dock_card_ref = el::ui::UseMemo<el::NodeRef>(0xD0C1u, [] { return el::NodeRef{}; });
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
  const bool is_running_target = is_running_bg || ctrl->isSessionRunningLive(target_sid);
  const bool just_finished = last_running.peek() && !is_running_target;
  if (last_running.peek() != is_running_target) {
    last_running.mutate() = is_running_target;
  }
  const bool dock_popup_active =
      (ctrl->composerCommandPopup() != ComposerCommandPopup::None) &&
      !ctrl->isComposerCommandPopupMain() &&
      (ctrl->composerCommandPopupTargetSid() == target_sid);
  if (dock_popup_active && dock_add_open.peek()) {
    dock_add_open.mutate() = false;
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
      ++cache->request_seq;  // 切为主会话同步镜像时作废在途异步投影，防止过期快照倒灌覆盖
      cache->loading = false;
      cache->loaded = true;
      cache->title = ctrl->activeSessionTitle();
      cache->items = ctrl->activeItems();
    } else if (ctrl->isLoadingSessions()) {
      // 冷启动会话目录扫描尚未完成前保持未加载态，扫描结束后自动重入加载，避免同步 SESSION_NOT_FOUND 粘滞
      cache->loading = false;
      cache->loaded = false;
    } else {
      cache->loading = true;
      cache->loaded = false;
      const uint64_t req_seq = ++cache->request_seq;
      const std::wstring fallback_title = tab.title;
      // 投影下沉至后台线程池执行，避免大历史非活动会话阻塞 UI 主线程
      ctrl->loadDockSessionProjectionAsync(
          target_sid,
          is_running_target,
          [cache, target_sid, req_seq, fallback_title](Result<ProjectedSessionView> projected) {
            if (cache->session_id != target_sid || cache->request_seq != req_seq) return;
            cache->loading = false;
            cache->loaded = true;
            if (!projected) {
              cache->items.clear();
              cache->error = utf::utf8ToWide(projected.error().message);
            } else {
              cache->items = std::move(projected.value().items);
              cache->title = !projected.value().title.empty() ? projected.value().title : fallback_title;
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
          if (is_running_target) {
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
                ++cache->request_seq;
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

    // 单帧仅取一次会话排队快照，同时服务 PendingSteeringBubble、占位提示与 QueueDock，避免重复加锁与拷贝
    const auto dock_pending_items = ctrl->queuedPromptsForSession(target_sid);

    // 对话流主体（滚动时自动关闭已点击固定的不可分支提示框）
    const uint64_t dock_dismiss_epoch = dock_scroll_dismiss.get();
    el::EmitSpec dock_scroll_spec;
    dock_scroll_spec.kind = el::ComponentKind::Box;
    dock_scroll_spec.layout = el::LayoutKind::Scroll;
    dock_scroll_spec.scroll.axis = el::Orientation::Vertical;
    dock_scroll_spec.scroll.showBar = true;
    dock_scroll_spec.scroll.onOffsetObserved = [dock_scroll_dismiss, dock_last_scroll_off,
                                                dock_open_tips](float off) mutable {
      if (dock_open_tips && *dock_open_tips > 0 &&
          std::fabs(off - dock_last_scroll_off.peek()) > 0.5f) {
        dock_last_scroll_off.mutate() = off;
        dock_scroll_dismiss.set(dock_scroll_dismiss.peek() + 1u);
      } else {
        dock_last_scroll_off.mutate() = off;
      }
    };
    el::Emit(dock_scroll_spec, el::Mod().fillMaxWidth().growWeight(1.f).clipContent(), [&]() {
      el::ui::Column(el::Mod().fillMaxWidth().padding(14.f, 12.f).gapSize(10.f), [&]() {
        // 侧栏对话（Dock 会话 / sidechat）插件槽位
        ctrl->uiPluginHost().renderSeat(pal, "sidebar.chat.conversation,sidechat.conversation", 240.f);
        if (!cache->error.empty()) {
          el::ui::Text(el::ui::TextProps{cache->error, el::Tk::kFontBase, el::Tk::kColorDanger},
                       el::Mod().fillMaxWidth());
          return;
        }
        if ((cache->loading || ctrl->isLoadingSessions()) && cache->items.empty()) {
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
        const bool can_fork_session = ctrl->canForkSession(target_sid);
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
            } else if (it.kind == ChatDisplayItem::Kind::Divider) {
              el::ui::Row(
                  el::Mod().fillMaxWidth().padding(0.f, 4.f, 0.f, 6.f).gapSize(8.f).alignItems(el::Align::Center),
                  [&]() {
                    el::ui::Box(el::Mod().growWeight(1.f).fixedHeight(0.5f).background(pal.border_hairline));
                    renderDshIcon(DshIcon::GitFork, 12.f, pal.text_tertiary);
                    el::FontSpec df = el::Tok::font(el::Tk::kFontBase);
                    df.size = 11.5f;
                    el::ui::TextProps dp{it.title, el::Tk::kFontBase, el::Tk::kColorTextPlaceholder};
                    dp.fontSpec = &df;
                    el::ui::Text(dp);
                    el::ui::Box(el::Mod().growWeight(1.f).fixedHeight(0.5f).background(pal.border_hairline));
                  });
            } else if (it.kind == ChatDisplayItem::Kind::TurnTail && it.has_asst_reply && can_fork_session) {
              const bool can_fork = it.can_fork_turn;
              el::ui::Row(el::Mod().fillMaxWidth().gapSize(6.f).alignItems(el::Align::Center), [&]() {
                if (can_fork) {
                  renderDshTooltip(
                      ctrl->tr(L"在新对话中分支", L"Branch into a new conversation"),
                      el::Placement::BelowCenter,
                      [&]() {
                        renderSmallIconBtn(
                            24.f,
                            [&]() { renderDshIcon(DshIcon::GitFork, 13.5f, pal.text_tertiary); },
                            [ctrl, target_sid, seq = it.end_seq]() {
                              ctrl->forkSessionAtSeqFor(target_sid, seq);
                            });
                      },
                      {}, 350);
                } else {
                  DshRichTooltipOpts tip_opts;
                  tip_opts.placement = el::Placement::BelowCenter;
                  tip_opts.delay_ms = 350;
                  tip_opts.open_on_click = true;
                  tip_opts.dismiss_epoch = dock_dismiss_epoch;
                  tip_opts.open_counter = dock_open_tips;
                  renderDshRichTooltip(
                      ctrl->tr(L"仅可从已完成轮次的最后一条消息分支",
                               L"Available only on the last message of a completed turn"),
                      tip_opts,
                      [&]() {
                        el::ui::Box(
                            el::Mod().fixedWidth(24.f).fixedHeight(24.f).opacity(0.4f)
                                .cursorShape(el::CursorShape::Arrow)
                                .alignItems(el::Align::Center).justifyContent(el::Justify::Center),
                            [&]() { renderDshIcon(DshIcon::GitFork, 13.5f, pal.text_tertiary); });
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

        // 运行中待注入插话气泡即时回显（支持纯附件与混合内容，与主区 PendingSteeringBubble 一致）
        if (is_running_target) {
          for (const auto& pq : dock_pending_items) {
            if (!pq.steering || (pq.text.empty() && pq.attachment_metas.empty())) continue;
            el::ui::Key(std::hash<std::string>{}("dock-steer:" + pq.id), [&]() {
              el::ui::Column(el::Mod().fillMaxWidth().gapSize(6.f).alignItems(el::Align::End), [&]() {
                if (!pq.attachment_metas.empty()) {
                  el::ui::Row(
                      el::Mod().fillMaxWidth().gapSize(6.f).wrapItems(true)
                          .justifyContent(el::Justify::End).alignItems(el::Align::Center),
                      [&]() {
                        for (size_t i = 0; i < pq.attachment_metas.size(); ++i) {
                          const auto& att = pq.attachment_metas[i];
                          el::ui::Key(static_cast<uint64_t>(i + 1), [&]() {
                            if (att.is_image && !att.local_path.empty()) {
                              el::ui::ImageProps ip;
                              ip.src = att.local_path;
                              ip.fit = el::ui::ImageFit::Cover;
                              el::ui::Image(ip, el::Mod().fixedWidth(56.f).fixedHeight(56.f).radius(12.f)
                                                    .border(pal.border_hairline, 0.5f));
                            } else {
                              const std::wstring fname =
                                  att.name.empty() ? std::wstring(ctrl->tr(L"文件", L"File")) : att.name;
                              el::ui::Row(
                                  el::Mod().fixedHeight(28.f).padding(8.f, 0.f).gapSize(6.f)
                                      .background(pal.bg_card_fill).border(pal.border_card, 0.5f)
                                      .radius(10.f).alignItems(el::Align::Center),
                                  [&]() {
                                    renderFileTypeBadge(fname, 16.f);
                                    el::FontSpec nf = el::Tok::font(el::Tk::kFontBase);
                                    nf.size = 12.f;
                                    el::ui::TextProps np{fname, el::Tk::kFontBase, el::Tk::kColorTextPrimary};
                                    np.fontSpec = &nf;
                                    np.maxLines = 1;
                                    np.ellipsis = true;
                                    el::ui::Text(np, el::Mod().maxSize(160.f, 20.f));
                                  });
                            }
                          });
                        }
                      });
                }
                if (!pq.text.empty()) {
                  const std::wstring masked = maskUserSecretsForDisplay(pq.text);
                  el::ui::Box(
                      el::Mod()
                          .fillMaxWidth()
                          .background(pal.bg_user_bubble)
                          .radius(14.f)
                          .padding(12.f, 9.f),
                      [&]() {
                        el::FontSpec uf = el::Tok::font(el::Tk::kFontBase);
                        uf.size = body_fs;
                        el::ui::TextProps up{masked, el::Tk::kFontBase, el::Tk::kColorTextPrimary};
                        up.fontSpec = &uf;
                        el::ui::Text(up, el::Mod().fillMaxWidth());
                      });
                }
              });
            });
          }
        }
      });
    });

    // 底部会话级隔离输入框（共享无状态编辑器/附件轨/+ 面板/补全子组件与 QueueDock，与主区零串台）
    el::ui::Box(el::Mod().fillMaxWidth().fixedHeight(0.5f).background(pal.border_hairline));

    auto trimWideLocal = [](std::wstring_view s) {
      while (!s.empty() && std::iswspace(s.front())) s.remove_prefix(1);
      while (!s.empty() && std::iswspace(s.back())) s.remove_suffix(1);
      return std::wstring(s);
    };
    const bool is_readonly_subagent = ctrl->isReadOnlySubagentSession(target_sid);
    auto submitDockSession = [ctrl, target_sid, cache, is_readonly_subagent, trimWideLocal](bool use_complementary) {
      if (is_readonly_subagent) return;
      const std::wstring cur_draft = ctrl->sessionDraft(target_sid);
      const auto cur_atts = ctrl->sessionAttachments(target_sid);
      if (trimWideLocal(cur_draft).empty() && cur_atts.empty()) return;
      ctrl->sendToSession(
          target_sid, utf::wideToUtf8(cur_draft), cur_atts,
          [cache](bool ok) {
            if (ok) {
              ++cache->request_seq;
              cache->loaded = false;
              cache->loading = false;
            }
          },
          use_complementary);
    };

    ComposerBinding dock_binding;
    dock_binding.target_session_id = target_sid;
    dock_binding.is_main_composer = false;
    dock_binding.is_hero = false;
    dock_binding.readonly = is_readonly_subagent;
    dock_binding.get_draft = [ctrl, target_sid]() { return ctrl->sessionDraft(target_sid); };
    dock_binding.set_draft = [ctrl, target_sid](std::wstring v) { ctrl->setSessionDraft(target_sid, std::move(v)); };
    dock_binding.get_attachments = [ctrl, target_sid]() { return ctrl->sessionAttachments(target_sid); };
    dock_binding.remove_attachment = [ctrl, target_sid](size_t idx) {
      ctrl->removePendingAttachmentForSession(target_sid, idx);
    };
    dock_binding.pick_attachments = [ctrl, target_sid]() { ctrl->pickAndAddAttachmentsForSession(target_sid); };
    dock_binding.add_dropped_files = [ctrl, target_sid](const std::vector<std::wstring>& files) {
      ctrl->addDroppedFilesForSession(target_sid, files);
    };
    dock_binding.handle_paste_files = [ctrl, target_sid](const std::vector<std::wstring>& files) {
      return ctrl->handleComposerPasteFilesForSession(target_sid, files);
    };
    dock_binding.handle_paste_image = [ctrl, target_sid](const el::ClipboardImage& img) {
      return ctrl->addPendingClipboardImageForSession(target_sid, img);
    };
    dock_binding.consume_range = [ctrl, target_sid](size_t s, size_t e) {
      return ctrl->consumeSessionDraftRange(target_sid, s, e);
    };
    dock_binding.get_caret_pos = [dock_caret]() { return dock_caret.peek(); };
    dock_binding.set_caret_pos = [dock_caret](int pos) mutable { dock_caret.mutate() = pos; };
    dock_binding.on_pick_slash_command = [ctrl, dock_binding, dock_focus_seq](
                                             const el::ui::MentionItem& item,
                                             size_t trigPos,
                                             size_t queryEnd) mutable -> bool {
      return executeComposerSlashPick(ctrl, dock_binding, item, /*from_add_menu=*/false, trigPos, queryEnd, dock_focus_seq);
    };
    dock_binding.on_submit = [ctrl, target_sid, is_running_target, is_readonly_subagent,
                              trimWideLocal, submitDockSession](bool ctrl_pressed) {
      if (is_readonly_subagent) return;
      const std::wstring cur_trimmed = trimWideLocal(ctrl->sessionDraft(target_sid));
      const bool cur_empty = cur_trimmed.empty() && ctrl->sessionAttachments(target_sid).empty();
      if (is_running_target && ctrl_pressed && cur_empty && ctrl->hasNextTurnQueueForSession(target_sid)) {
        ctrl->steerAllQueuedPromptsForSession(target_sid);
        return;
      }
      submitDockSession(is_running_target && ctrl_pressed);
    };

    // 缓存上一帧非空 "+" 菜单候选，确保面板退场动效期间仍有内容可绘制
    auto& cached_dock_add_items = el::ui::UseMemo<std::vector<el::ui::MentionItem>>(
        0xD0C2u, [] { return std::vector<el::ui::MentionItem>{}; });
    if (dock_add_open.get() && !is_readonly_subagent) {
      auto fresh = buildComposerAddMenuItems(ctrl, dock_binding);
      if (!fresh.empty()) cached_dock_add_items = std::move(fresh);
    }
    const auto& dock_add_items = cached_dock_add_items;
    auto execDockAddItem = [ctrl, dock_binding, dock_focus_seq](const el::ui::MentionItem& item) mutable {
      (void)executeComposerSlashPick(ctrl, dock_binding, item, /*from_add_menu=*/true,
                                     std::wstring::npos, 0, dock_focus_seq);
    };

    const bool dock_has_next_turn = std::any_of(
        dock_pending_items.begin(), dock_pending_items.end(),
        [](const AppController::QueuedPromptItem& q) { return !q.steering; });

    const std::wstring dock_draft = ctrl->sessionDraft(target_sid);
    const std::wstring dock_trimmed = trimWideLocal(dock_draft);
    const auto dock_atts = ctrl->sessionAttachments(target_sid);
    const bool dock_plan_mode = !is_readonly_subagent && ctrl->isPlanModeForSession(target_sid);
    const bool dock_can_send = !is_readonly_subagent && (!dock_trimmed.empty() || !dock_atts.empty());
    const bool dock_empty_with_queue =
        !is_readonly_subagent && is_running_target && !dock_add_open.get() &&
        dock_trimmed.empty() && dock_atts.empty() && dock_has_next_turn;

    el::ui::Column(el::Mod().fillMaxWidth().padding(10.f, 8.f).gapSize(0.f), [&]() {
      if (!is_readonly_subagent) {
        renderComposerQueueDock(ctrl, pal, target_sid, 8.f, true, &dock_pending_items);
      }
      el::EmitSpec dock_card_spec;
      dock_card_spec.kind = el::ComponentKind::Box;
      dock_card_spec.layout = el::LayoutKind::Column;
      dock_card_spec.onEvent = [ctrl, target_sid, dock_focus_seq, is_readonly_subagent](el::Event& ev) mutable -> bool {
        if (!is_readonly_subagent && ev.type == el::EventType::DropFiles && ev.files && ev.fileCount > 0) {
          std::vector<std::wstring> dropped;
          dropped.reserve(static_cast<size_t>(ev.fileCount));
          for (int i = 0; i < ev.fileCount; ++i) {
            if (ev.files[i]) dropped.emplace_back(ev.files[i]);
          }
          ctrl->addDroppedFilesForSession(target_sid, dropped);
          dock_focus_seq.set(dock_focus_seq.peek() + 1u);
          ev.stop();
          return true;
        }
        return false;
      };
      dock_card_ref = el::Emit(
          dock_card_spec,
          el::Mod()
              .fillMaxWidth()
              .background(pal.bg_elevated)
              .border(pal.border_hairline, 0.5f)
              .radius(18.f)
              .padding(8.f, 6.f)
              .gapSize(6.f),
          [&]() {
            renderComposerAttachmentRail(pal, dock_binding, 320.f, dock_lightbox);
            const std::wstring_view dock_placeholder =
                is_readonly_subagent
                    ? ctrl->tr(L"子代理委派历史为只读会话", L"Subagent transcript is read-only")
                    : (dock_empty_with_queue
                           ? ctrl->tr(L"Ctrl+Enter 插话发送全部排队消息", L"Ctrl+Enter steers all queued messages")
                           : (dock_plan_mode
                                  ? ctrl->tr(L"描述你的任务以生成计划", L"Describe your task to generate plan")
                                  : ctrl->tr(L"向此会话发送消息, / 指令, @ 文件或对话…",
                                             L"Message this session, / commands, @ files or sessions…")));
            renderComposerMentionEditor(
                ctrl, pal, dock_binding, dock_card_ref, dock_focus_seq,
                dock_add_open, dock_add_active, dock_add_scroll, dock_add_items, execDockAddItem,
                dock_placeholder, 1, 6, 32.f);

            el::ui::Row(el::Mod().fillMaxWidth().padding(2.f, 0.f).gapSize(8.f).alignItems(el::Align::Center), [&]() {
              renderComposerAddMenu(
                  ctrl, pal, dock_add_open.get() && !is_readonly_subagent,
                  [ctrl, target_sid, dock_add_open, dock_add_active, dock_add_scroll,
                   dock_focus_seq, is_readonly_subagent]() mutable {
                    if (is_readonly_subagent) return;
                    const bool next = !dock_add_open.peek();
                    if (next) {
                      if (!ctrl->isComposerCommandPopupMain() &&
                          ctrl->composerCommandPopupTargetSid() == target_sid) {
                        ctrl->closeComposerCommandPopup(false);
                      }
                      dock_add_active.set(0);
                      dock_add_scroll.set(0.f);
                      dock_focus_seq.set(dock_focus_seq.peek() + 1u);
                    }
                    dock_add_open.set(next);
                  });

              if (dock_plan_mode) {
                renderPlanModeActivePill(ctrl, pal, [ctrl, target_sid]() {
                  ctrl->setPlanModeForSession(target_sid, false, /*record_audit=*/true, "/plan off");
                });
              }

              el::ui::Box(el::Mod().growWeight(1.f));

              // 对齐原版 InputBar 单一主按钮语义：运行且空草稿为停止，运行且非空草稿遵循繁忙发送行为，空闲为发送
              const bool dock_busy_send = !is_readonly_subagent && is_running_target && dock_can_send;
              const bool dock_primary_stops = !is_readonly_subagent && is_running_target && !dock_can_send;
              const bool dock_interactive = dock_primary_stops || dock_can_send;
              const el::Color send_bg = dock_interactive ? pal.accent : pal.accent.withAlpha(0.4f);
              const el::Color send_hover = dock_interactive ? pal.accent_hover : send_bg;

              std::wstring_view dock_btn_label;
              DshIcon dock_btn_icon = DshIcon::ArrowUp;
              if (dock_primary_stops) {
                dock_btn_label = ctrl->tr(L"停止生成", L"Stop generating");
                dock_btn_icon = DshIcon::StopSquare;
              } else if (dock_busy_send) {
                if (dock_trimmed.starts_with(L"/")) {
                  dock_btn_label = ctrl->tr(L"发送消息", L"Send message");
                } else {
                  const bool steer = (ctrl->config().busy_enter_behavior == "steer");
                  dock_btn_label = steer ? ctrl->tr(L"插话发送", L"Steer message")
                                         : ctrl->tr(L"排队发送", L"Queue message");
                }
              } else {
                dock_btn_label = ctrl->tr(L"发送消息", L"Send message");
              }

              renderDshTooltip(
                  dock_btn_label,
                  el::Placement::AboveCenter,
                  [&]() {
                    renderHoverSurface(
                        el::LayoutKind::Row,
                        el::Mod().fixedWidth(28.f).fixedHeight(28.f)
                            .alignItems(el::Align::Center).justifyContent(el::Justify::Center)
                            .cursorShape(dock_interactive ? el::CursorShape::Hand : el::CursorShape::Arrow),
                        send_bg, send_hover, 999.f, el::Color(0u), 0.f,
                        [ctrl, target_sid, dock_primary_stops, dock_can_send, submitDockSession](el::Event& ev) {
                          if (ev.type != el::EventType::PointerDown || ev.button != 0) return false;
                          if (dock_primary_stops) {
                            ctrl->stopSessionById(target_sid);
                            ev.stop();
                            return true;
                          }
                          if (dock_can_send) {
                            submitDockSession(false);
                            ev.stop();
                            return true;
                          }
                          return false;
                        },
                        [&]() { renderDshIcon(dock_btn_icon, 14.f, el::Color(0xFFFFFFFFu)); });
                  },
                  {}, 500, !dock_interactive);
            });
          });
      renderComposerAddMenuOverlay(ctrl, pal, dock_card_ref, dock_add_open, dock_add_active,
                                   dock_add_scroll, dock_add_items, execDockAddItem);
      renderComposerCommandPopup(
          ctrl, pal, dock_card_ref,
          [dock_focus_seq]() mutable { dock_focus_seq.set(dock_focus_seq.peek() + 1u); },
          target_sid, /*anchor_is_main=*/false);
      renderAttachmentLightbox(ctrl, pal, dock_lightbox);
    });
  });
  });
}

}  // namespace dsh::ui
